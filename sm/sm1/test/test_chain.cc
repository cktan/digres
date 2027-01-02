/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_chain.cc -- chained stores (../ROWSTORE.md): their column
 * family, and the chain_ calls on them.
 */

#include "doctest.h"
#include "util.h"

#include "chain.h"
#include "db.h"
#include "session.h"
#include "sm0_codec.h"
#include "sm1.h"

#include <string.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <rocksdb/db.h>

using namespace sm1_internal;

namespace {

/* Begin a transaction at level, failing the test on an error. */
void begin_xct(sm1::session_t *s,
               sm1::xctlevel_t level = sm1::xctlevel_t::read_committed) {
  REQUIRE_MESSAGE(sm1::begin(s, level) == 0, sm1::errmsg());
}

/* Commit, failing the test on an error. */
void commit_xct(sm1::session_t *s) {
  REQUIRE_MESSAGE(sm1::commit(s) == 0, sm1::errmsg());
}

/* Make a chained store in its own transaction, failing on an error. */
uint64_t mkchain(sm1::session_t *s) {
  uint64_t storeid = 0;
  begin_xct(s);
  REQUIRE_MESSAGE(sm1::mkstore(s, storeid, false, true) == 0, sm1::errmsg());
  commit_xct(s);
  return storeid;
}

/* The column families the session's database holds, by name. */
std::vector<std::string> cf_names(sm1::session_t *s) {
  std::vector<std::string> names;
  REQUIRE(rocksdb::DB::ListColumnFamilies(rocksdb::DBOptions(),
                                          s->db->rdb->GetName(), &names)
              .ok());
  return names;
}

/* Whether names holds name. */
bool has(const std::vector<std::string> &names, const std::string &name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

/* A home directory with database "db" and one session on it. */
struct chain_fixture_t {
  home_t home;
  sm1::session_t *s = nullptr;

  /* Make "db" and open the session. */
  chain_fixture_t() {
    REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
    s = open();
  }

  /* Another session on "db". */
  sm1::session_t *open() {
    sm1::session_t *out = opendb(home.env(), "db", nullptr);
    REQUIRE_MESSAGE(out, sm1::errmsg());
    return out;
  }
};

} // namespace

TEST_CASE("a chained store is one column family, and stays chained across "
          "a reopen") {
  // Verify that a chained store is one CF, named chain.N, whose flag
  // survives a reopen.
  // 1. Make a chained store and a plain one, and commit.
  // 2. Confirm the chained one's CF is chain.N, flagged, and the plain
  //    one's store.N; neither has another CF.
  // 3. Write a chained key; close every session and reopen: the store
  //    is chained still, and its key reads.
  // 4. Drop the chained store, commit, and run GC: its CF goes.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  uint64_t p = 0;
  begin_xct(f.s);
  REQUIRE(sm1::mkstore(f.s, p) == 0);
  commit_xct(f.s);

  store_t st = db_store(f.s->db, c);
  REQUIRE(st.cf);
  CHECK(st.chained);
  CHECK(st.cf->GetName() == store_cf_name(c, true));
  store_t sp = db_store(f.s->db, p);
  REQUIRE(sp.cf);
  CHECK(!sp.chained);
  CHECK(sp.cf->GetName() == store_cf_name(p));
  std::vector<std::string> names = cf_names(f.s);
  CHECK(!has(names, store_cf_name(c)));
  CHECK(!has(names, store_cf_name(p, true)));

  begin_xct(f.s);
  REQUIRE(sm1::chain_insert(f.s, c, "k", "v1") == 0);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  commit_xct(f.s);
  REQUIRE(sm1::closedb(f.s) == 0);
  // Detach closes the database, so the reattach opens it anew.
  f.home.reattach();
  f.s = f.open();
  st = db_store(f.s->db, c);
  CHECK(st.chained);
  CHECK(!db_store(f.s->db, p).chained);
  bool chained = false;
  REQUIRE(sm1::store_chained(f.s, c, chained) == 0);
  CHECK(chained);
  begin_xct(f.s);
  std::string_view v;
  REQUIRE(sm1::chain_read(f.s, c, "k", v) == 0);
  CHECK(v == "v2");
  commit_xct(f.s);

  begin_xct(f.s);
  REQUIRE(sm1::rmstore(f.s, c) == 0);
  commit_xct(f.s);
  gc_run_once(f.s->db);
  CHECK(!db_store(f.s->db, c).cf);
  names = cf_names(f.s);
  CHECK(!has(names, store_cf_name(c, true)));
  CHECK(has(names, store_cf_name(p)));
}

TEST_CASE("an aborted chained store leaves no column family behind") {
  // Verify that abort drops the CF a chained mkstore made.
  // 1. Make a chained store and abort.
  // 2. Confirm its CF is not left in the database.
  chain_fixture_t f;
  uint64_t c = 0;
  begin_xct(f.s);
  REQUIRE(sm1::mkstore(f.s, c, false, true) == 0);
  REQUIRE(sm1::abort(f.s) == 0);
  CHECK(!db_store(f.s->db, c).cf);
  std::vector<std::string> names = cf_names(f.s);
  CHECK(!has(names, store_cf_name(c, true)));
}

TEST_CASE("a temporary store may be chained") {
  // Verify a temporary chained store: the session's own, no lock, and
  // writable in a read-only transaction.
  // 1. Make a temporary chained store; it says it is chained.
  // 2. Insert and update a key, and read it back; lock it, which
  //    holds nothing.
  // 3. In a read-only transaction, update it again and read it.
  // 4. Another session does not see the store.
  chain_fixture_t f;
  uint64_t c = 0;
  begin_xct(f.s);
  REQUIRE(sm1::mkstore(f.s, c, true, true) == 0);
  bool chained = false;
  REQUIRE(sm1::store_chained(f.s, c, chained) == 0);
  CHECK(chained);
  REQUIRE(sm1::chain_insert(f.s, c, "k", "v1") == 0);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  std::string_view v;
  REQUIRE(sm1::chain_read(f.s, c, "k", v) == 0);
  CHECK(v == "v2");
  CHECK(sm1::chain_lock_row(f.s, c, "k", sm1::SM_LOCKMODE_EX) == 0);
  commit_xct(f.s);

  REQUIRE(sm1::begin(f.s, sm1::xctlevel_t::read_committed, true) == 0);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v3") == 0);
  REQUIRE(sm1::chain_read(f.s, c, "k", v) == 0);
  CHECK(v == "v3");
  commit_xct(f.s);

  sm1::session_t *t = f.open();
  CHECK(sm1::store_chained(t, c, chained) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
}

namespace {

/* The chained value of key a read sees now, or "-" for none. */
std::string chain_get(sm1::session_t *s, uint64_t storeid,
                      std::string_view key) {
  std::string_view v;
  int r = sm1::chain_read(s, storeid, key, v);
  REQUIRE_MESSAGE(r >= 0, sm1::errmsg());
  return r == 1 ? "-" : std::string(v);
}

/* Each old version of storeid, decoded, in id order. */
std::vector<chain_version_t> old_entries(sm1::session_t *s, uint64_t storeid,
                                         std::vector<std::string> *payloads) {
  store_t st = db_store(s->db, storeid);
  std::vector<chain_version_t> out;
  rocksdb::ReadOptions ro;
  ro.total_order_seek = true;
  std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
  for (it->Seek(std::string(1, key_class_old)); it->Valid(); it->Next()) {
    chain_version_t v;
    REQUIRE(chain_decode(it->value(), &v, true));
    payloads->push_back(v.payload.ToString());
    out.push_back(v);
  }
  return out;
}

/* Write key in its own transaction with op, failing on an error. */
void chain_put(sm1::session_t *s, uint64_t storeid, std::string_view key,
               std::string_view value, bool insert) {
  begin_xct(s);
  int r = insert ? sm1::chain_insert(s, storeid, key, value)
                 : sm1::chain_update(s, storeid, key, value);
  REQUIRE_MESSAGE(r == 0, sm1::errmsg());
  commit_xct(s);
}

} // namespace

namespace {

/* The version under key k of the chained store c: its CURR, or with old
 * the OLD one whose payload is payload. Fails the test if none is. */
chain_version_t raw_version(sm1::session_t *s, uint64_t c, bool old,
                            const std::string &k, const std::string &payload,
                            std::string &buf) {
  store_t st = db_store(s->db, c);
  REQUIRE(st.cf != nullptr);
  chain_version_t v;
  if (!old) {
    REQUIRE(st.rdb->Get(rocksdb::ReadOptions(), st.cf, curr_key(k), &buf).ok());
    REQUIRE(chain_decode(buf, &v, false));
    return v;
  }
  rocksdb::ReadOptions ro;
  ro.total_order_seek = true;
  std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
  for (it->Seek(old_key(0)); it->Valid() && it->key()[0] == key_class_old;
       it->Next()) {
    buf.assign(it->value().data(), it->value().size());
    if (chain_decode(buf, &v, true) && v.payload.ToString() == payload) {
      return v;
    }
  }
  FAIL("no OLD version holds " << payload);
  return v;
}

} // namespace

TEST_CASE("a committed version copied by a write carries its commit_ts") {
  // Verify a write that copies a committed version stamps the copy with
  // its writer's commit_ts, so a CF:txn sweep that stamped the original
  // and deleted the writer's record leaves the copy readable
  // (../GC.md §1).
  // 1. Insert "k" as "v1" and commit: its version is unstamped, in the
  //    memtable, as nothing has compacted it.
  // 2. Update "k" to "v2" and commit: "v1" moves to OLD; its copy there
  //    is stamped.
  // 3. Update "k" to "v3" past a savepoint, and roll back to it: "v2"
  //    goes back to CURR at once; the version put back is stamped.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  std::string buf;
  begin_xct(f.s);
  REQUIRE(sm1::chain_insert(f.s, c, "k", "v1") == 0);
  commit_xct(f.s);

  // 2.
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  commit_xct(f.s);
  chain_version_t v1 = raw_version(f.s, c, true, "k", "v1", buf);
  CHECK((v1.flags & version_stamped) != 0);
  CHECK(v1.commit_ts > 0);

  // 3.
  begin_xct(f.s);
  int depth = sm1::savepoint(f.s);
  REQUIRE(depth == 1);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v3") == 0);
  REQUIRE(sm1::rollback(f.s, depth) == 0);
  chain_version_t v2 = raw_version(f.s, c, false, "k", "", buf);
  CHECK(v2.payload.ToString() == "v2");
  CHECK((v2.flags & version_stamped) != 0);
  CHECK(v2.commit_ts > v1.commit_ts);
  commit_xct(f.s);
}

TEST_CASE("a chained key is written and read as a versioned one is") {
  // Verify the chained calls' basic contract on one key.
  // 1. Insert a key and read it back in the same transaction; a
  //    second insert fails with SM_ERR_DUPKEY.
  // 2. Update it, read the new value, commit; another session sees it.
  // 3. The store's versioned key of the same bytes is another key.
  // 4. Erase it: a read finds none, and an update fails NOTFOUND.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  begin_xct(f.s);
  REQUIRE(sm1::chain_insert(f.s, c, "k", "v1") == 0);
  CHECK(chain_get(f.s, c, "k") == "v1");
  CHECK(sm1::chain_insert(f.s, c, "k", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_DUPKEY);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  CHECK(chain_get(f.s, c, "k") == "v2");
  commit_xct(f.s);

  sm1::session_t *t = f.open();
  begin_xct(t);
  CHECK(chain_get(t, c, "k") == "v2");
  std::string_view v;
  CHECK(sm1::read(t, c, "k", v) == 1);
  commit_xct(t);

  begin_xct(f.s);
  REQUIRE(sm1::chain_erase(f.s, c, "k") == 0);
  CHECK(chain_get(f.s, c, "k") == "-");
  CHECK(sm1::chain_update(f.s, c, "k", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  commit_xct(f.s);
  begin_xct(t);
  CHECK(chain_get(t, c, "k") == "-");
  commit_xct(t);
}

TEST_CASE("a snapshot older than a chained key's newest version follows the "
          "chain") {
  // Verify that a reader that does not see CURR's version finds its own
  // in OLD, however many writes ago.
  // 1. Insert k = v1 and commit.
  // 2. Begin a repeatable read transaction and read v1.
  // 3. Update k to v2, then to v3, committing each.
  // 4. Confirm the old snapshot still reads v1, two versions back, and a
  //    new one v3; OLD holds v1 and v2.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");
  chain_put(f.s, c, "k", "v2", false);
  chain_put(f.s, c, "k", "v3", false);
  CHECK(chain_get(t, c, "k") == "v1");
  commit_xct(t);
  begin_xct(t);
  CHECK(chain_get(t, c, "k") == "v3");
  commit_xct(t);
  std::vector<std::string> payloads;
  old_entries(f.s, c, &payloads);
  CHECK(payloads == std::vector<std::string>{"v1", "v2"});
}

TEST_CASE("a conflicting chained write aborts with no key latch held") {
  // Verify the engine-side abort of a conflicting chained write runs
  // without the key's write latch (../LOCKMGR.md §3.5).
  // 1. Under repeatable read, T reads "k"; another transaction changes
  //    it and commits.
  // 2. T's update of "k" conflicts. As T aborts, a hook looks at the
  //    latch of "k" from another thread.
  // 3. The latch is free.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");
  chain_put(f.s, c, "k", "v2", false);
  bool held = true;
  t->db->test_in_fail_retryable = [&] {
    std::thread([&] {
      std::mutex &m = lock_latch(t->db, c, "k");
      held = !m.try_lock();
      if (!held) {
        m.unlock();
      }
    }).join();
  };
  CHECK(sm1::chain_update(t, c, "k", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  CHECK_FALSE(held);
}

TEST_CASE("a chained write meets the conflicts a versioned one does") {
  // Verify first-committer-wins and read committed's SM_ERR_UPDATED.
  // 1. Under repeatable read, update a key another transaction changed
  //    and committed since the snapshot: SM_ERR_CONFLICT.
  // 2. Under read committed, the same: SM_ERR_UPDATED.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *t = f.open();

  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");
  chain_put(f.s, c, "k", "v2", false);
  CHECK(sm1::chain_update(t, c, "k", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);

  begin_xct(t);
  chain_put(f.s, c, "k", "v3", false);
  CHECK(sm1::chain_update(t, c, "k", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_UPDATED);
  REQUIRE(sm1::abort(t) == 0);
}

TEST_CASE("an aborted chained write is passed by readers and writers") {
  // Verify that a dead version left in CURR costs a hop, never a wrong
  // answer, and that the next writer overwrites it.
  // 1. Insert k = v1 and commit.
  // 2. Update k to v2 and to v3 in one transaction, and abort it.
  // 3. Confirm a reader sees v1, behind both dead versions.
  // 4. Begin a repeatable read reader, then update k to v4 and commit.
  // 5. Confirm the reader still sees v1 and a new one v4, and that the
  //    dead v2 in OLD is unlinked while v1 is displaced by the writer.
  // An abort repairs nothing, and leaves the dead versions in place.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v3") == 0);
  REQUIRE(sm1::abort(f.s) == 0);

  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");
  chain_put(f.s, c, "k", "v4", false);
  CHECK(chain_get(t, c, "k") == "v1");
  commit_xct(t);
  begin_xct(t);
  CHECK(chain_get(t, c, "k") == "v4");
  commit_xct(t);

  std::vector<std::string> payloads;
  std::vector<chain_version_t> old = old_entries(f.s, c, &payloads);
  REQUIRE(payloads == std::vector<std::string>{"v1", "v2"});
  CHECK(!(old[0].flags & chain_unlinked));
  CHECK((old[1].flags & chain_unlinked));
}

TEST_CASE("a chained writer waits for another's uncommitted version") {
  // Verify that an uncommitted chained version is its writer's lock.
  // 1. Erase a key, uncommitted.
  // 2. In another thread, insert the key: it waits.
  // 3. Commit the erase: the insert goes in, and reads back.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  begin_xct(f.s);
  REQUIRE(sm1::chain_erase(f.s, c, "k") == 0);
  sm1::session_t *t = f.open();
  std::atomic<int> done{-2};
  std::thread th([&] {
    REQUIRE(sm1::begin(t, sm1::xctlevel_t::read_committed) == 0);
    done = sm1::chain_insert(t, c, "k", "v2");
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(done == -2);
  commit_xct(f.s);
  th.join();
  CHECK(done == 0);
  CHECK(chain_get(t, c, "k") == "v2");
  commit_xct(t);
}

TEST_CASE("the chained calls refuse a store that is not chained") {
  // Verify the chained calls' refusal of a versioned store.
  // 1. A chained write on a versioned store fails SM_ERR_INVALID.
  // 2. So does a chained read, and a chained cursor.
  chain_fixture_t f;
  uint64_t p = 0;
  begin_xct(f.s);
  REQUIRE(sm1::mkstore(f.s, p) == 0);
  commit_xct(f.s);
  begin_xct(f.s);
  CHECK(sm1::chain_insert(f.s, p, "k", "v") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  std::string_view v;
  CHECK(sm1::chain_read(f.s, p, "k", v) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  sm1::scan_t *c = nullptr;
  CHECK(sm1::chain_scan(f.s, p, nullptr, 0, 0, nullptr, 0, 0, c) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  REQUIRE(sm1::abort(f.s) == 0);
}

namespace {

/* Every key and value a chained cursor over [lo, hi] hands out. */
std::vector<std::string> chain_rows(sm1::session_t *s, uint64_t storeid,
                                    const char *lo, int lo_incl, const char *hi,
                                    int hi_incl) {
  sm1::scan_t *c = nullptr;
  REQUIRE_MESSAGE(sm1::chain_scan(s, storeid, lo, lo ? strlen(lo) : 0, lo_incl,
                                  hi, hi ? strlen(hi) : 0, hi_incl, c) == 0,
                  sm1::errmsg());
  std::vector<std::string> out;
  std::string_view k, v;
  int r;
  while ((r = sm1::scannxt(c, k, v)) == 0) {
    out.push_back(std::string(k) + "=" + std::string(v));
  }
  CHECK(r == 1);
  sm1::scanend(c);
  return out;
}

} // namespace

TEST_CASE("a chained cursor hands out each key as its view sees it") {
  // Verify the chained cursor's bounds, and its walk into OLD.
  // 1. Insert a, b, c, d and commit.
  // 2. Open a repeatable read reader's view, then update b, erase c,
  //    insert e, and commit.
  // 3. Confirm the old view scans a..d as they were, with each bound
  //    inclusive and exclusive, and a new view the new rows.
  chain_fixture_t f;
  uint64_t st = mkchain(f.s);
  begin_xct(f.s);
  for (const char *k : {"a", "b", "c", "d"}) {
    REQUIRE(sm1::chain_insert(f.s, st, k, std::string(k) + "1") == 0);
  }
  commit_xct(f.s);
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, st, "a") == "a1");
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, st, "b", "b2") == 0);
  REQUIRE(sm1::chain_erase(f.s, st, "c") == 0);
  REQUIRE(sm1::chain_insert(f.s, st, "e", "e2") == 0);
  commit_xct(f.s);

  using rows_t = std::vector<std::string>;
  CHECK(chain_rows(t, st, nullptr, 0, nullptr, 0) ==
        rows_t{"a=a1", "b=b1", "c=c1", "d=d1"});
  CHECK(chain_rows(t, st, "b", 1, "c", 1) == rows_t{"b=b1", "c=c1"});
  CHECK(chain_rows(t, st, "b", 0, "d", 0) == rows_t{"c=c1"});
  commit_xct(t);
  begin_xct(t);
  CHECK(chain_rows(t, st, nullptr, 0, nullptr, 0) ==
        rows_t{"a=a1", "b=b2", "d=d1", "e=e2"});
  commit_xct(t);
}

TEST_CASE("a chained cursor does not see writes made after it opened") {
  // Verify the cursor's view is fixed at open, its own later writes too.
  // 1. Insert a and b and commit; open a cursor over the store.
  // 2. In the same transaction, update b and insert c.
  // 3. Confirm the cursor hands out a and b as they were, and seeks
  //    forward only.
  chain_fixture_t f;
  uint64_t st = mkchain(f.s);
  begin_xct(f.s);
  REQUIRE(sm1::chain_insert(f.s, st, "a", "a1") == 0);
  REQUIRE(sm1::chain_insert(f.s, st, "b", "b1") == 0);
  commit_xct(f.s);
  begin_xct(f.s);
  sm1::scan_t *c = nullptr;
  REQUIRE(sm1::chain_scan(f.s, st, nullptr, 0, 0, nullptr, 0, 0, c) == 0);
  REQUIRE(sm1::chain_update(f.s, st, "b", "b2") == 0);
  REQUIRE(sm1::chain_insert(f.s, st, "c", "c2") == 0);
  std::string_view k, v;
  REQUIRE(sm1::scannxt(c, k, v) == 0);
  CHECK(k == "a");
  REQUIRE(sm1::scan_seek(c, "b", 1) == 0);
  REQUIRE(sm1::scannxt(c, k, v) == 0);
  CHECK(k == "b");
  CHECK(v == "b1");
  CHECK(sm1::scan_seek(c, "a", 1) == -1);
  CHECK(sm1::scannxt(c, k, v) == 1);
  sm1::scanend(c);
  commit_xct(f.s);
}

namespace {

/* CURR's version of key, decoded, its payload copied into *payload. */
chain_version_t curr_of(sm1::session_t *s, uint64_t storeid,
                        std::string_view key, std::string *payload) {
  store_t st = db_store(s->db, storeid);
  rocksdb::PinnableSlice buf;
  chain_version_t v;
  rocksdb::Status got =
      st.rdb->Get(rocksdb::ReadOptions(), st.cf,
                  curr_key(rocksdb::Slice(key.data(), key.size())), &buf);
  if (got.IsNotFound()) {
    *payload = "-";
    return v;
  }
  REQUIRE(got.ok());
  REQUIRE(chain_decode(buf, &v, false));
  *payload = v.payload.ToString();
  return v;
}

/* Write key's CURR again with the OLD id prev in it, outside sm1. */
void set_prev(sm1::session_t *s, uint64_t storeid, std::string_view key,
              uint64_t prev) {
  store_t st = db_store(s->db, storeid);
  const std::string k = std::string(1, key_class_current) + std::string(key);
  std::string value;
  REQUIRE(st.rdb->Get(rocksdb::ReadOptions(), st.cf, k, &value).ok());
  chain_version_t v;
  REQUIRE(chain_decode(value, &v, false));
  v.prev = prev;
  REQUIRE(st.rdb->Put(rocksdb::WriteOptions(), st.cf, k, chain_value(v, false))
              .ok());
}

} // namespace

TEST_CASE("a rollback to a savepoint puts chained versions back") {
  // Verify that chained writes under a savepoint are undone in CURR.
  // 1. Insert k = v1 and commit.
  // 2. Update k to v2, set a savepoint, update k to v3 and insert n.
  // 3. Roll back to the savepoint: k reads v2 and n none, and CURR
  //    holds v2 itself, with n's key gone.
  // 4. Update k to v4 and commit; a reader sees v4, and an older
  //    snapshot v1.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");

  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  int depth = sm1::savepoint(f.s);
  REQUIRE(depth == 1);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v3") == 0);
  REQUIRE(sm1::chain_insert(f.s, c, "n", "n1") == 0);
  REQUIRE(sm1::rollback(f.s, depth) == 0);
  CHECK(chain_get(f.s, c, "k") == "v2");
  CHECK(chain_get(f.s, c, "n") == "-");
  std::string payload;
  curr_of(f.s, c, "k", &payload);
  CHECK(payload == "v2");
  curr_of(f.s, c, "n", &payload);
  CHECK(payload == "-");
  REQUIRE(sm1::chain_update(f.s, c, "k", "v4") == 0);
  commit_xct(f.s);

  CHECK(chain_get(t, c, "k") == "v1");
  commit_xct(t);
  begin_xct(t);
  CHECK(chain_get(t, c, "k") == "v4");
  commit_xct(t);
}

namespace {

/* Compact a chained store's CF to the bottom, through GC. */
void compact_chain(sm1::session_t *s, uint64_t storeid) {
  store_t st = db_store(s->db, storeid);
  rocksdb::CompactRangeOptions opt;
  opt.bottommost_level_compaction = rocksdb::BottommostLevelCompaction::kForce;
  REQUIRE(st.rdb->CompactRange(opt, st.cf, nullptr, nullptr).ok());
}

} // namespace

TEST_CASE("compaction reports a dead chained version, and GC puts it back") {
  // Verify the repair (../GC.md §4.2): an abort leaves its versions,
  // readers pass them, and the compaction filter queues the key for
  // the GC worker, which puts the version before them back.
  // 1. Insert k = v1 and n = n1 and commit; update k to v2 and v3,
  //    insert m, delete n, and abort. Commit another store, so a
  //    snapshot is past the dead versions' timestamps.
  // 2. Readers see k = v1, n = n1 and no m; the dead versions are
  //    still each key's newest, and the reads queue the three keys,
  //    once each.
  // 3. Compact, and run GC once: k's newest version is v1 again, n's
  //    n1, and m's key is gone; the old versions passed are unlinked.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  chain_put(f.s, c, "n", "n1", true);
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v3") == 0);
  REQUIRE(sm1::chain_insert(f.s, c, "m", "m1") == 0);
  REQUIRE(sm1::chain_erase(f.s, c, "n") == 0);
  REQUIRE(sm1::abort(f.s) == 0);
  // A commit past the dead versions' timestamps: a reader's snapshot
  // then reaches them, and finds their writer dead.
  mkchain(f.s);

  // Hold gc_run_mu, which a GC run takes first, so the database's own
  // GC thread takes nothing from the queue meanwhile.
  std::unique_lock<std::mutex> run(f.s->db->gc_run_mu);
  begin_xct(f.s);
  CHECK(chain_get(f.s, c, "k") == "v1");
  CHECK(chain_get(f.s, c, "n") == "n1");
  CHECK(chain_get(f.s, c, "m") == "-");
  CHECK(chain_rows(f.s, c, nullptr, 0, nullptr, 0) ==
        std::vector<std::string>{"k=v1", "n=n1"});
  commit_xct(f.s);
  std::string payload;
  curr_of(f.s, c, "k", &payload);
  CHECK(payload == "v3");
  curr_of(f.s, c, "m", &payload);
  CHECK(payload == "m1");
  CHECK(f.s->db->repairs.size() == 3);
  run.unlock();

  compact_chain(f.s, c);
  gc_run_once(f.s->db);
  chain_version_t k = curr_of(f.s, c, "k", &payload);
  CHECK(payload == "v1");
  CHECK(k.prev == 0);
  curr_of(f.s, c, "n", &payload);
  CHECK(payload == "n1");
  curr_of(f.s, c, "m", &payload);
  CHECK(payload == "-");
  std::vector<std::string> payloads;
  for (const chain_version_t &v : old_entries(f.s, c, &payloads)) {
    CHECK((v.flags & chain_unlinked));
  }
  CHECK(payloads.size() == 3);
  begin_xct(f.s);
  CHECK(chain_get(f.s, c, "k") == "v1");
  commit_xct(f.s);
}

TEST_CASE("GC harvests what no snapshot of a chained store needs") {
  // Verify the chained compaction filters: OLD keeps what a snapshot
  // needs and drops the rest, and CURR loses its deletes and is
  // stamped.
  // 1. Insert k = v1, then update it to v2 and v3, committing each;
  //    insert d and erase it.
  // 2. Hold a repeatable read snapshot from before v2, and compact:
  //    the reader still reads v1, through OLD.
  // 3. End the reader and compact again: OLD is empty, d's key is gone
  //    from CURR, and k's version there is stamped and reads v3.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");
  chain_put(f.s, c, "k", "v2", false);
  chain_put(f.s, c, "k", "v3", false);
  chain_put(f.s, c, "d", "d1", true);
  begin_xct(f.s);
  REQUIRE(sm1::chain_erase(f.s, c, "d") == 0);
  commit_xct(f.s);

  compact_chain(f.s, c);
  CHECK(chain_get(t, c, "k") == "v1");
  commit_xct(t);

  compact_chain(f.s, c);
  std::vector<std::string> payloads;
  old_entries(f.s, c, &payloads);
  CHECK(payloads.empty());
  std::string payload;
  curr_of(f.s, c, "d", &payload);
  CHECK(payload == "-");
  chain_version_t k = curr_of(f.s, c, "k", &payload);
  CHECK(payload == "v3");
  CHECK((k.flags & version_stamped));
  begin_xct(t);
  CHECK(chain_get(t, c, "k") == "v3");
  CHECK(chain_get(t, c, "d") == "-");
  commit_xct(t);
}

TEST_CASE("a chained cursor does not see an old version stamped after its "
          "snapshot") {
  // Verify that a stamped version written before a cursor's snapshot,
  // but committed after it, is not seen: its stamp, not its write
  // timestamp, decides (../XCTMGR.md §3.3).
  // 1. Insert k = v1 and commit.
  // 2. Update k to v2 in a transaction w, and leave it open; insert j
  //    and commit, so visible_ts passes v2's write (../XCTMGR.md §3.2).
  // 3. Begin a repeatable read reader t and read k: its snapshot is past
  //    v2's write, and before its commit.
  // 4. Commit w, then update k to v3, so v2 goes to OLD; compact, which
  //    stamps v2 with w's commit, since t's snapshot keeps it.
  // 5. Confirm t's cursor reads k = v1, and a new view's k = v3.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *w = f.open();
  begin_xct(w);
  REQUIRE(sm1::chain_update(w, c, "k", "v2") == 0);
  chain_put(f.s, c, "j", "j1", true);
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");
  commit_xct(w);
  chain_put(f.s, c, "k", "v3", false);
  compact_chain(f.s, c);
  std::vector<std::string> payloads;
  std::vector<chain_version_t> old = old_entries(f.s, c, &payloads);
  REQUIRE(payloads == std::vector<std::string>{"v1", "v2"});
  REQUIRE((old[1].flags & version_stamped));

  using rows_t = std::vector<std::string>;
  CHECK(chain_rows(t, c, nullptr, 0, nullptr, 0) == rows_t{"j=j1", "k=v1"});
  commit_xct(t);
  begin_xct(t);
  CHECK(chain_rows(t, c, nullptr, 0, nullptr, 0) == rows_t{"j=j1", "k=v3"});
  commit_xct(t);
}

TEST_CASE("GC drops unlinked OLD entries, and the CF:txn sweep keeps "
          "chained reads right") {
  // Verify that a repair's unlinked entries go, and that once the
  // sweep deletes status records, chained versions read by their
  // stamps.
  // 1. Insert k = v1 and commit; update it to v2 and abort; compact
  //    and run GC: the repair puts v1 back and unlinks its old entry.
  // 2. Hold a snapshot from before v3; update k to v3 and commit.
  // 3. Compact: v1's displaced entry stays for the snapshot, stamped
  //    twice; the unlinked one stays too, as the snapshot, taken from
  //    visible_ts, is older than the ts it was unlinked at.
  // 4. Run the CF:txn sweep to its end: the snapshot still reads v1.
  // 5. End the snapshot and compact: OLD is empty, and k reads v3.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  REQUIRE(sm1::abort(f.s) == 0);
  compact_chain(f.s, c);
  gc_run_once(f.s->db);
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");
  chain_put(f.s, c, "k", "v3", false);

  compact_chain(f.s, c);
  std::vector<std::string> payloads;
  std::vector<chain_version_t> old = old_entries(f.s, c, &payloads);
  REQUIRE(payloads == std::vector<std::string>{"v1", "v1"});
  CHECK((old[0].flags & chain_unlinked));
  CHECK((old[1].flags & version_stamped));
  CHECK((old[1].flags & chain_displaced_stamped));

  CHECK(gc_sweep_txn(f.s->db, true) >= 0);
  CHECK(gc_sweep_txn(f.s->db, false) >= 0);
  CHECK(chain_get(t, c, "k") == "v1");
  commit_xct(t);

  compact_chain(f.s, c);
  payloads.clear();
  old_entries(f.s, c, &payloads);
  CHECK(payloads.empty());
  begin_xct(t);
  CHECK(chain_get(t, c, "k") == "v3");
  commit_xct(t);
}

TEST_CASE("the chained calls a row layer needs: insert_new, old images, "
          "moves, read_latest and locks") {
  // Verify the rest of the chained surface sm2's rows use.
  // 1. insert_new a key; update and erase it with a pin, each handing
  //    back the row replaced.
  // 2. erase_moved a key: an update of it fails SM_ERR_MOVED, and an
  //    insert goes in over it.
  // 3. At read committed, after SM_ERR_UPDATED, lock the key and
  //    read_latest it: the newest value, and the update then goes in.
  // 4. Under repeatable read, a lock on a key changed since the snapshot
  //    fails SM_ERR_CONFLICT; a trylock on a key another holds returns 1.
  // 5. The store is not empty, compacts, and its size is estimated.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  bool empty = false;
  begin_xct(f.s);
  REQUIRE(sm1::store_empty(f.s, c, empty) == 0);
  CHECK(empty);
  REQUIRE(sm1::chain_insert_new(f.s, c, "n", "n1") == 0);
  sm1::rawpin_t *pin = sm1::rawpin_new();
  std::string_view old;
  REQUIRE(sm1::chain_update(f.s, c, "n", "n2", pin, old) == 0);
  CHECK(old == "n1");
  REQUIRE(sm1::chain_erase(f.s, c, "n", pin, old) == 0);
  CHECK(old == "n2");
  REQUIRE(sm1::chain_insert(f.s, c, "m", "m1") == 0);
  REQUIRE(sm1::chain_erase_moved(f.s, c, "m", pin, old) == 0);
  CHECK(old == "m1");
  CHECK(sm1::chain_update(f.s, c, "m", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_MOVED);
  REQUIRE(sm1::chain_insert(f.s, c, "m", "m2") == 0);
  REQUIRE(sm1::chain_insert(f.s, c, "k", "v1") == 0);
  commit_xct(f.s);
  sm1::rawpin_free(pin);

  sm1::session_t *t = f.open();
  begin_xct(t);
  chain_put(f.s, c, "k", "v2", false);
  CHECK(sm1::chain_update(t, c, "k", "x") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_UPDATED);
  REQUIRE(sm1::chain_lock_row(t, c, "k", sm1::SM_LOCKMODE_EX) == 0);
  std::string_view v;
  REQUIRE(sm1::chain_read_latest(t, c, "k", v) == 0);
  CHECK(v == "v2");
  REQUIRE(sm1::chain_update(t, c, "k", "v3") == 0);

  begin_xct(f.s, sm1::xctlevel_t::repeatable_read);
  CHECK(sm1::chain_trylock_row(f.s, c, "k", sm1::SM_LOCKMODE_SH) == 1);
  commit_xct(t);
  CHECK(sm1::chain_lock_row(f.s, c, "k", sm1::SM_LOCKMODE_SH) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);

  begin_xct(f.s);
  REQUIRE(sm1::store_empty(f.s, c, empty) == 0);
  CHECK(!empty);
  CHECK(chain_get(f.s, c, "k") == "v3");
  commit_xct(f.s);
  REQUIRE(sm1::compact(f.s, c) == 0);
  uint64_t disk = 0, mem = 0;
  REQUIRE(sm1::chain_approxsize(f.s, c, nullptr, 0, nullptr, 0, disk, mem) ==
          0);
  CHECK(disk + mem > 0);
}

TEST_CASE("a bulk load puts chained keys in CURR, as a batch and as files") {
  // Verify a load stream declared chained, small and large, and a
  // rollback past one.
  // 1. Load three chained keys and one versioned key into an empty
  //    chained store, a batch: each reads back through its own calls.
  // 2. Load a thousand chained keys into another, past
  //    load_small_bytes, so they go in as files.
  // 3. Load into a third under a savepoint and roll back to it: the
  //    store is empty again.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::options_t opt;
  opt.load_small_bytes = 4096;
  sm1::session_t *s = opendb(home.env(), "db", &opt);
  REQUIRE_MESSAGE(s, sm1::errmsg());
  uint64_t a = mkchain(s), b = mkchain(s), c = mkchain(s);

  begin_xct(s);
  sm1::loader_t *l = nullptr;
  size_t chained = 0, versioned = 0;
  REQUIRE(sm1::load_open(s, a, l) == 0);
  REQUIRE(sm1::load_stream(l, false, chained, true) == 0);
  REQUIRE(sm1::load_stream(l, false, versioned) == 0);
  for (const char *k : {"k3", "k1", "k2"}) {
    REQUIRE(sm1::load_put(l, chained, k, std::string(k) + "v") == 0);
  }
  REQUIRE(sm1::load_put(l, versioned, "t1", "tv") == 0);
  REQUIRE(sm1::load_close(l) == 0);
  CHECK(chain_get(s, a, "k2") == "k2v");
  std::string_view v;
  REQUIRE(sm1::read(s, a, "t1", v) == 0);
  CHECK(v == "tv");
  commit_xct(s);
  begin_xct(s);
  CHECK(chain_rows(s, a, nullptr, 0, nullptr, 0) ==
        std::vector<std::string>{"k1=k1v", "k2=k2v", "k3=k3v"});
  commit_xct(s);

  begin_xct(s);
  REQUIRE(sm1::load_open(s, b, l) == 0);
  REQUIRE(sm1::load_stream(l, true, chained, true) == 0);
  for (int i = 0; i < 1000; i++) {
    char k[16];
    snprintf(k, sizeof(k), "k%06d", i);
    REQUIRE(sm1::load_put(l, chained, k, std::string(100, 'x')) == 0);
  }
  REQUIRE(sm1::load_close(l) == 0);
  commit_xct(s);
  begin_xct(s);
  CHECK(chain_rows(s, b, nullptr, 0, nullptr, 0).size() == 1000);
  CHECK(chain_get(s, b, "k000500") == std::string(100, 'x'));
  commit_xct(s);

  begin_xct(s);
  int depth = sm1::savepoint(s);
  REQUIRE(sm1::load_open(s, c, l) == 0);
  REQUIRE(sm1::load_stream(l, false, chained, true) == 0);
  REQUIRE(sm1::load_put(l, chained, "k", "v") == 0);
  REQUIRE(sm1::load_close(l) == 0);
  CHECK(chain_get(s, c, "k") == "v");
  REQUIRE(sm1::rollback(s, depth) == 0);
  bool empty = false;
  REQUIRE(sm1::store_empty(s, c, empty) == 0);
  CHECK(empty);
  commit_xct(s);
}

TEST_CASE("a session's handle of a store is read again once the store map "
          "changes") {
  // Verify that a session's store handles (../DBMGR.md) follow
  // the database's stores: a dropped store's handle has no CF, a new
  // store's is read, and handles of an older map go at the
  // transaction's end.
  // 1. Session A reads chained store c: it keeps c's handle, at the
  //    store map's version now.
  // 2. Session B drops c, and GC drops its CF: the version is raised,
  //    and A's handle of c has none.
  // 3. B makes store d: A reads d's key, and c is not there for it;
  //    at the end of A's transaction its handle of c is gone, d's
  //    kept.
  // 4. A makes store e and aborts, and makes e2 in a savepoint it
  //    rolls back: neither handle has a CF, and both go at the end.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v", true);
  begin_xct(f.s);
  CHECK(chain_get(f.s, c, "k") == "v");
  commit_xct(f.s);
  uint64_t v0 = f.s->db->stores_version.load();
  REQUIRE(f.s->store_handles.count(c));
  CHECK(f.s->store_handles.at(c).version == v0);

  sm1::session_t *t = f.open();
  begin_xct(t);
  REQUIRE(sm1::rmstore(t, c) == 0);
  commit_xct(t);
  gc_run_once(f.s->db);
  CHECK(f.s->db->stores_version.load() > v0);
  CHECK(!session_store(f.s, c).cf);

  uint64_t d = mkchain(t);
  chain_put(t, d, "k", "w", true);
  begin_xct(f.s);
  CHECK(chain_get(f.s, d, "k") == "w");
  std::string_view v;
  CHECK(sm1::chain_read(f.s, c, "k", v) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  commit_xct(f.s);
  CHECK(!f.s->store_handles.count(c));
  CHECK(f.s->store_handles.count(d));

  uint64_t e = 0, e2 = 0;
  begin_xct(f.s);
  REQUIRE(sm1::mkstore(f.s, e, false, true) == 0);
  REQUIRE(sm1::chain_insert(f.s, e, "k", "x") == 0);
  REQUIRE(sm1::abort(f.s) == 0);
  CHECK(!session_store(f.s, e).cf);
  begin_xct(f.s);
  int depth = sm1::savepoint(f.s);
  REQUIRE(depth == 1);
  REQUIRE(sm1::mkstore(f.s, e2, false, true) == 0);
  REQUIRE(sm1::chain_insert(f.s, e2, "k", "x") == 0);
  REQUIRE(sm1::rollback(f.s, depth) == 0);
  CHECK(!session_store(f.s, e2).cf);
  commit_xct(f.s);
  CHECK(!f.s->store_handles.count(e));
  CHECK(!f.s->store_handles.count(e2));
  REQUIRE(sm1::closedb(t) == 0);
}

namespace {

/* Each key's row as single reads give them: the value, or "-". */
std::vector<std::string> single_reads(sm1::session_t *s, uint64_t storeid,
                                      const std::vector<std::string> &keys) {
  std::vector<std::string> out;
  for (const std::string &k : keys) {
    out.push_back(chain_get(s, storeid, k));
  }
  return out;
}

/*
 * Each key's row as one batch read gives them, through iter if given:
 * the value, or "-".
 */
std::vector<std::string> batch_reads(sm1::session_t *s, uint64_t storeid,
                                     const std::vector<std::string> &keys,
                                     sm1::batch_iter_t *iter = nullptr) {
  size_t n = keys.size();
  std::vector<std::string_view> kv(keys.begin(), keys.end());
  std::vector<std::unique_ptr<sm1::rawpin_t>> own;
  std::vector<sm1::rawpin_t *> pins;
  for (size_t i = 0; i < n; i++) {
    own.push_back(std::make_unique<sm1::rawpin_t>());
    pins.push_back(own.back().get());
  }
  std::vector<std::string_view> data(n);
  std::vector<int> rc(n, -2);
  REQUIRE_MESSAGE(sm1::chain_read_batch(s, storeid, kv.data(), n, pins.data(),
                                        data.data(), rc.data(), iter) == 0,
                  sm1::errmsg());
  std::vector<std::string> out;
  for (size_t i = 0; i < n; i++) {
    REQUIRE((rc[i] == 0 || rc[i] == 1));
    out.push_back(rc[i] == 1 ? "-" : std::string(data[i]));
  }
  for (sm1::rawpin_t *p : pins) {
    sm1::unpin(p);
  }
  return out;
}

} // namespace

TEST_CASE("a read reports a dead chained version, and GC puts it back") {
  // Verify each kind of read queues the dead newest version it passes
  // (../GC.md §4.2), so a repair needs no compaction.
  // 1. Insert p, b and s, commit, then update each and abort: each
  //    key's newest version is dead. Commit another store, so a
  //    snapshot is past the dead versions' timestamps.
  // 2. Read p by a point read, b by a batch read and s by a cursor,
  //    then read all three again.
  // 3. The queue holds the three keys, once each.
  // 4. Run GC once, with no compaction: each key's newest version is
  //    the one before the abort.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  for (const char *k : {"p", "b", "s"}) {
    chain_put(f.s, c, k, std::string(k) + "1", true);
  }
  begin_xct(f.s);
  for (const char *k : {"p", "b", "s"}) {
    REQUIRE(sm1::chain_update(f.s, c, k, "dead") == 0);
  }
  REQUIRE(sm1::abort(f.s) == 0);
  // A commit past the dead versions' timestamps: a reader's snapshot
  // then reaches them, and finds their writer dead.
  mkchain(f.s);

  {
    // Hold gc_run_mu, so the database's own GC thread takes nothing.
    std::lock_guard<std::mutex> run(f.s->db->gc_run_mu);
    for (int round = 0; round < 2; round++) {
      begin_xct(f.s);
      CHECK(chain_get(f.s, c, "p") == "p1");
      CHECK(batch_reads(f.s, c, {"b"}) == std::vector<std::string>{"b1"});
      CHECK(chain_rows(f.s, c, "s", 1, "s", 1) ==
            std::vector<std::string>{"s=s1"});
      commit_xct(f.s);
    }
    CHECK(f.s->db->repairs.size() == 3);
  }
  gc_run_once(f.s->db);
  for (const char *k : {"p", "b", "s"}) {
    std::string payload;
    curr_of(f.s, c, k, &payload);
    CHECK(payload == std::string(k) + "1");
  }
}

TEST_CASE("a batch read gives each key's row as a single read does") {
  // Verify sm1::chain_read_batch against sm1::chain_read
  // (../ROWSTORE.md).
  // 1. Write k0..k9; update k1 twice and k2 once, so older versions
  //    are in OLD; erase k5. Session C takes a snapshot before the
  //    updates, R a snapshot after.
  // 2. Session W updates k3 and inserts k7b, uncommitted.
  // 3. Session O, this one, updates k4 and erases k6, uncommitted.
  // 4. Over keys out of order, repeated, and missing, and over them
  //    in ascending order, which one iterator reads, each session's
  //    batch gives what its single reads give, row by row.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  for (int i = 0; i < 10; i++) {
    chain_put(f.s, c, "k" + std::to_string(i), "v" + std::to_string(i), true);
  }
  sm1::session_t *old = f.open();
  begin_xct(old, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(old, c, "k1") == "v1");
  chain_put(f.s, c, "k1", "v1b", false);
  chain_put(f.s, c, "k1", "v1c", false);
  chain_put(f.s, c, "k2", "v2b", false);
  begin_xct(f.s);
  REQUIRE(sm1::chain_erase(f.s, c, "k5") == 0);
  commit_xct(f.s);
  sm1::session_t *now = f.open();
  begin_xct(now, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(now, c, "k0") == "v0");

  sm1::session_t *w = f.open();
  begin_xct(w);
  REQUIRE(sm1::chain_update(w, c, "k3", "v3w") == 0);
  REQUIRE(sm1::chain_insert(w, c, "k7b", "w") == 0);
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k4", "v4o") == 0);
  REQUIRE(sm1::chain_erase(f.s, c, "k6") == 0);

  std::vector<std::string> keys = {"k9", "k1", "k2",  "k3", "k1", "k5",
                                   "k4", "k6", "k7b", "zz", "k0", "k2"};
  std::vector<std::string> sorted = {"a",  "k0", "k1",  "k2", "k3", "k4", "k5",
                                     "k6", "k7", "k7b", "k8", "k9", "zz"};
  for (sm1::session_t *s : {old, now, f.s}) {
    std::vector<std::string> single = single_reads(s, c, keys);
    CHECK(batch_reads(s, c, keys) == single);
    CHECK(batch_reads(s, c, sorted) == single_reads(s, c, sorted));
  }
  CHECK(batch_reads(old, c, {"k1", "k2", "k5"}) ==
        std::vector<std::string>{"v1", "v2", "v5"});
  CHECK(batch_reads(now, c, {"k1", "k2", "k5", "k3"}) ==
        std::vector<std::string>{"v1c", "v2b", "-", "v3"});
  CHECK(batch_reads(f.s, c, {"k4", "k6", "k7b"}) ==
        std::vector<std::string>{"v4o", "-", "-"});
  CHECK(batch_reads(f.s, c, {}).empty());
  REQUIRE(sm1::abort(w) == 0);
  REQUIRE(sm1::abort(f.s) == 0);
  commit_xct(old);
  commit_xct(now);
  sm1::closedb(old);
  sm1::closedb(now);
  sm1::closedb(w);
}

TEST_CASE("a batch read's kept iterator reads the store as it is now") {
  // Verify that an iterator kept from one batch read to the next
  // sees what a new one would: other sessions' commits, the
  // session's own writes, and a store compacted in between.
  // 1. Write k0..k9. Read k1..k4 in a batch through a kept iterator.
  // 2. Session W updates k2 and commits. A new statement reads k2
  //    as W wrote it, through the same iterator.
  // 3. This session updates k3 and erases k4: the next batch reads
  //    its own writes.
  // 4. Compact the store, so its files change; W updates k1. The
  //    next batch reads W's k1, and a single read agrees.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  for (int i = 0; i < 10; i++) {
    chain_put(f.s, c, "k" + std::to_string(i), "v" + std::to_string(i), true);
  }
  std::vector<std::string> keys = {"k1", "k2", "k3", "k4"};
  sm1::batch_iter_t *iter = sm1::batch_iter_new();
  begin_xct(f.s);
  CHECK(batch_reads(f.s, c, keys, iter) ==
        std::vector<std::string>{"v1", "v2", "v3", "v4"});
  CHECK(sm1::batch_iter_held(iter));

  sm1::session_t *w = f.open();
  chain_put(w, c, "k2", "w2", false);
  REQUIRE(sm1::stmt_begin(f.s) == 0);
  CHECK(batch_reads(f.s, c, keys, iter) ==
        std::vector<std::string>{"v1", "w2", "v3", "v4"});

  REQUIRE(sm1::chain_update(f.s, c, "k3", "o3") == 0);
  REQUIRE(sm1::chain_erase(f.s, c, "k4") == 0);
  REQUIRE(sm1::stmt_begin(f.s) == 0);
  CHECK(batch_reads(f.s, c, keys, iter) ==
        std::vector<std::string>{"v1", "w2", "o3", "-"});

  REQUIRE(sm1::compact(f.s, c) == 0);
  chain_put(w, c, "k1", "w1", false);
  REQUIRE(sm1::stmt_begin(f.s) == 0);
  CHECK(batch_reads(f.s, c, keys, iter) ==
        std::vector<std::string>{"w1", "w2", "o3", "-"});
  CHECK(batch_reads(f.s, c, keys, iter) == single_reads(f.s, c, keys));
  commit_xct(f.s);
  sm1::batch_iter_free(iter);
  sm1::closedb(w);
}

TEST_CASE("a batch read's kept iterator goes with the transaction") {
  // Verify that sm1 lets go of a kept iterator where it ends its
  // cursors, so one its caller never frees holds no RocksDB files.
  // 1. A batch read keeps an iterator; the commit lets it go.
  // 2. Kept again, a rollback to a savepoint lets it go; the next
  //    batch keeps one again, and the abort lets that go.
  // 3. Kept again, the session's close lets it go, and it is freed
  //    after the session is gone.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  for (int i = 0; i < 4; i++) {
    chain_put(f.s, c, "k" + std::to_string(i), "v" + std::to_string(i), true);
  }
  std::vector<std::string> keys = {"k0", "k1", "k2", "k3"};
  sm1::batch_iter_t *iter = sm1::batch_iter_new();
  CHECK(!sm1::batch_iter_held(iter));
  begin_xct(f.s);
  batch_reads(f.s, c, keys, iter);
  CHECK(sm1::batch_iter_held(iter));
  commit_xct(f.s);
  CHECK(!sm1::batch_iter_held(iter));

  begin_xct(f.s);
  int depth = sm1::savepoint(f.s);
  batch_reads(f.s, c, keys, iter);
  CHECK(sm1::batch_iter_held(iter));
  REQUIRE(sm1::rollback(f.s, depth) == 0);
  CHECK(!sm1::batch_iter_held(iter));
  batch_reads(f.s, c, keys, iter);
  CHECK(sm1::batch_iter_held(iter));
  REQUIRE(sm1::abort(f.s) == 0);
  CHECK(!sm1::batch_iter_held(iter));

  begin_xct(f.s);
  batch_reads(f.s, c, keys, iter);
  CHECK(sm1::batch_iter_held(iter));
  sm1::closedb(f.s);
  f.s = nullptr;
  CHECK(!sm1::batch_iter_held(iter));
  sm1::batch_iter_free(iter);
}

TEST_CASE("a batch read's kept iterator gives way to MultiGet for scattered "
          "keys") {
  // Verify that a batch whose keys are too far apart to step between
  // marks its kept iterator, and that the iterator's later batches of
  // the store are read by MultiGet alone; close keys keep it.
  // 1. Write r0000..r0999.
  // 2. Batches of close keys through one iterator: it stays held.
  // 3. A batch of close keys, then a gap: the steps reached keys past
  //    the first, so it stays held.
  // 4. Through another iterator, a batch of scattered keys: it is let
  //    go. Its next batches, scattered and close, make none.
  // 5. An iterator made scattered makes none, for close keys too.
  //    Every batch gives what single reads give.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  char buf[16];
  begin_xct(f.s);
  for (int i = 0; i < 1000; i++) {
    snprintf(buf, sizeof buf, "r%04d", i);
    REQUIRE(sm1::chain_insert(f.s, c, buf, buf) == 0);
  }
  commit_xct(f.s);
  begin_xct(f.s);
  std::vector<std::string> close1 = {"r0100", "r0101", "r0102"};
  std::vector<std::string> close2 = {"r0200", "r0201", "r0203"};
  std::vector<std::string> gap = {"r0300", "r0301", "r0302", "r0900"};
  std::vector<std::string> far1 = {"r0000", "r0500", "r0900"};
  std::vector<std::string> far2 = {"r0010", "r0510", "r0910"};
  sm1::batch_iter_t *iter = sm1::batch_iter_new();
  CHECK(batch_reads(f.s, c, close1, iter) == close1);
  CHECK(sm1::batch_iter_held(iter));
  CHECK(batch_reads(f.s, c, close2, iter) == close2);
  CHECK(sm1::batch_iter_held(iter));
  CHECK(batch_reads(f.s, c, gap, iter) == gap);
  CHECK(sm1::batch_iter_held(iter));

  sm1::batch_iter_t *other = sm1::batch_iter_new();
  CHECK(batch_reads(f.s, c, far1, other) == far1);
  CHECK(!sm1::batch_iter_held(other));
  CHECK(batch_reads(f.s, c, far2, other) == far2);
  CHECK(!sm1::batch_iter_held(other));
  CHECK(batch_reads(f.s, c, close1, other) == close1);
  CHECK(!sm1::batch_iter_held(other));

  sm1::batch_iter_t *told = sm1::batch_iter_new(true);
  CHECK(batch_reads(f.s, c, close1, told) == close1);
  CHECK(!sm1::batch_iter_held(told));
  CHECK(batch_reads(f.s, c, close2, told) == close2);
  CHECK(!sm1::batch_iter_held(told));
  commit_xct(f.s);
  sm1::batch_iter_free(iter);
  sm1::batch_iter_free(other);
  sm1::batch_iter_free(told);
}

TEST_CASE("a batch of ascending keys is read by steps and seeks alike") {
  // Verify chain_read_batch's iterator over ascending keys, stepping
  // over short gaps and seeking past long ones.
  // 1. Write r0000..r0999 but every third; erase every tenth written.
  // 2. Over ascending runs with gaps of 1, 3, 9 and 40 keys between
  //    them, a batch gives what single reads give.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  begin_xct(f.s);
  char buf[16];
  for (int i = 0; i < 1000; i++) {
    if (i % 3 != 0) {
      snprintf(buf, sizeof buf, "r%04d", i);
      REQUIRE(sm1::chain_insert(f.s, c, buf, buf) == 0);
    }
  }
  commit_xct(f.s);
  begin_xct(f.s);
  for (int i = 0; i < 1000; i += 10) {
    if (i % 3 != 0) {
      snprintf(buf, sizeof buf, "r%04d", i);
      REQUIRE(sm1::chain_erase(f.s, c, buf) == 0);
    }
  }
  commit_xct(f.s);
  begin_xct(f.s);
  for (int gap : {1, 3, 9, 40}) {
    CAPTURE(gap);
    std::vector<std::string> keys;
    for (int i = 5; i < 1000; i += gap) {
      snprintf(buf, sizeof buf, "r%04d", i);
      keys.push_back(buf);
    }
    CHECK(batch_reads(f.s, c, keys) == single_reads(f.s, c, keys));
  }
  commit_xct(f.s);
}

TEST_CASE("rows of an ascending batch stay in their pins past the call") {
  // Verify rows a batch read leaves pinned in its iterator's blocks
  // stay valid until each pin lets go, whatever comes after.
  // 1. Write k000..k199 and compact them into a file, so a read pins
  //    blocks of it.
  // 2. Read every other key, ascending, into pins.
  // 3. Write each key again, flush and compact: the pinned rows still
  //    read as they were.
  // 4. Let go of half, read the rest again, let go of all.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  char buf[16];
  begin_xct(f.s);
  for (int i = 0; i < 200; i++) {
    snprintf(buf, sizeof buf, "k%03d", i);
    REQUIRE(sm1::chain_insert(f.s, c, buf, std::string(buf) + "-old") == 0);
  }
  commit_xct(f.s);
  begin_xct(f.s);
  REQUIRE(sm1::compact(f.s, c) == 0);
  std::vector<std::string> keys;
  for (int i = 0; i < 200; i += 2) {
    snprintf(buf, sizeof buf, "k%03d", i);
    keys.push_back(buf);
  }
  size_t n = keys.size();
  std::vector<std::string_view> kv(keys.begin(), keys.end());
  std::vector<std::unique_ptr<sm1::rawpin_t>> own;
  std::vector<sm1::rawpin_t *> pins;
  for (size_t i = 0; i < n; i++) {
    own.push_back(std::make_unique<sm1::rawpin_t>());
    pins.push_back(own.back().get());
  }
  std::vector<std::string_view> data(n);
  std::vector<int> rc(n, -2);
  REQUIRE(sm1::chain_read_batch(f.s, c, kv.data(), n, pins.data(), data.data(),
                                rc.data()) == 0);
  commit_xct(f.s);
  begin_xct(f.s);
  for (int i = 0; i < 200; i++) {
    snprintf(buf, sizeof buf, "k%03d", i);
    REQUIRE(sm1::chain_update(f.s, c, buf, std::string(buf) + "-new") == 0);
  }
  commit_xct(f.s);
  begin_xct(f.s);
  REQUIRE(sm1::compact(f.s, c) == 0);
  for (size_t i = 0; i < n; i++) {
    CHECK(0 == rc[i]);
    CHECK(keys[i] + "-old" == data[i]);
  }
  for (size_t i = 0; i < n; i += 2) {
    sm1::unpin(pins[i]);
  }
  for (size_t i = 1; i < n; i += 2) {
    CHECK(keys[i] + "-old" == data[i]);
  }
  for (sm1::rawpin_t *p : pins) {
    sm1::unpin(p);
  }
  commit_xct(f.s);
}

namespace {

/* What a key_kept_fn saw, and what it answers. */
struct kept_probe_t {
  bool answer = true;
  int calls = 0;
  std::string old_row, new_row;
};

/* A key_kept_fn that records its rows and answers the probe's answer. */
bool probe_kept(void *ctx, std::string_view old_row,
                std::string_view new_row) noexcept {
  auto *p = static_cast<kept_probe_t *>(ctx);
  p->calls++;
  p->old_row = std::string(old_row);
  p->new_row = std::string(new_row);
  return p->answer;
}

} // namespace

TEST_CASE("an update that keeps its key is flagged, and passes a KS lock") {
  // Verify the NKU write of ../LOCKMGR.md §1.13 against KS.
  // 1. Insert k = v1, then hold k in KS in session t.
  // 2. Update k to v2 with a kept that says yes: it does not wait,
  //    and kept saw v1 and v2.
  // 3. Confirm CURR's version is flagged key-kept.
  // 4. A KS lock of another session passes over the version in flight;
  //    an S lock would wait, so trylock in S answers 1.
  // 5. Commit all; update k to v3 with no kept: the version is not
  //    flagged, and OLD's copy of v2 keeps its flag.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *t = f.open();
  sm1::session_t *u = f.open();
  begin_xct(t);
  REQUIRE(sm1::chain_lock_row(t, c, "k", sm1::SM_LOCKMODE_KS) == 0);

  kept_probe_t probe;
  begin_xct(f.s);
  REQUIRE_MESSAGE(sm1::chain_update(f.s, c, "k", "v2", probe_kept, &probe) == 0,
                  sm1::errmsg());
  CHECK(probe.calls == 1);
  CHECK(probe.old_row == "v1");
  CHECK(probe.new_row == "v2");
  std::string buf;
  CHECK((raw_version(f.s, c, false, "k", "", buf).flags & version_key_kept));

  begin_xct(u, sm1::xctlevel_t::repeatable_read);
  CHECK(sm1::chain_trylock_row(u, c, "k", sm1::SM_LOCKMODE_KS) == 0);
  CHECK(sm1::chain_trylock_row(u, c, "k", sm1::SM_LOCKMODE_SH) == 1);
  commit_xct(f.s);
  commit_xct(t);
  commit_xct(u);

  chain_put(f.s, c, "k", "v3", false);
  CHECK(!(raw_version(f.s, c, false, "k", "", buf).flags & version_key_kept));
  CHECK((raw_version(f.s, c, true, "k", "v2", buf).flags & version_key_kept));
}

TEST_CASE("an update that changes its key waits for KS, and KS waits for it") {
  // Verify that a key-changing write is X: it meets KS both ways.
  // 1. Hold k in KS in session t.
  // 2. In another thread, update k with a kept that says no: it waits.
  // 3. Commit t: the update goes in, unflagged.
  // 4. With the update in flight, a KS trylock answers 1.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *t = f.open();
  sm1::session_t *u = f.open();
  begin_xct(t);
  REQUIRE(sm1::chain_lock_row(t, c, "k", sm1::SM_LOCKMODE_KS) == 0);

  kept_probe_t probe;
  probe.answer = false;
  std::atomic<int> done{-2};
  std::thread th([&] {
    REQUIRE(sm1::begin(f.s, sm1::xctlevel_t::read_committed) == 0);
    done = sm1::chain_update(f.s, c, "k", "v2", probe_kept, &probe);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(done == -2);
  commit_xct(t);
  th.join();
  REQUIRE(done == 0);
  std::string buf;
  CHECK(!(raw_version(f.s, c, false, "k", "", buf).flags & version_key_kept));

  begin_xct(u);
  CHECK(sm1::chain_trylock_row(u, c, "k", sm1::SM_LOCKMODE_KS) == 1);
  commit_xct(f.s);
  CHECK(sm1::chain_trylock_row(u, c, "k", sm1::SM_LOCKMODE_KS) == 0);
  commit_xct(u);
}

TEST_CASE("KS's currency check passes a committed update that kept the key") {
  // Verify the check of ../LOCKMGR.md §1.6 in KS, above read committed.
  // 1. Begin three repeatable read readers of k = v1.
  // 2. Update k to v2, keeping the key, and commit.
  // 3. The first reader's KS lock is taken; the second's S lock fails
  //    with SM_ERR_CONFLICT.
  // 4. Update k to v3, changing the key, and commit: the third
  //    reader's KS lock fails with SM_ERR_CONFLICT, though v2 kept it.
  // A conflict ends its transaction, so neither failed reader aborts.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *r[3];
  for (sm1::session_t *&s : r) {
    s = f.open();
    begin_xct(s, sm1::xctlevel_t::repeatable_read);
    CHECK(chain_get(s, c, "k") == "v1");
  }
  kept_probe_t probe;
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2", probe_kept, &probe) == 0);
  commit_xct(f.s);

  CHECK(sm1::chain_lock_row(r[0], c, "k", sm1::SM_LOCKMODE_KS) == 0);
  commit_xct(r[0]);
  CHECK(sm1::chain_lock_row(r[1], c, "k", sm1::SM_LOCKMODE_SH) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);

  chain_put(f.s, c, "k", "v3", false);
  CHECK(sm1::chain_lock_row(r[2], c, "k", sm1::SM_LOCKMODE_KS) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
}

TEST_CASE("an update over the writer's own key change is not flagged") {
  // Verify that the flag says the key is the last committed version's.
  // 1. In one transaction, update k changing the key, then again with a
  //    kept that says yes: neither version is flagged, and kept is
  //    not asked, as the version it would compare against changed it.
  // 2. A KS trylock of another session answers 1: it waits for the
  //    writer, as for any key change.
  // 3. In one transaction, insert j, then update it with a kept that
  //    says yes: the update is not flagged, and KS waits for it.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *u = f.open();
  kept_probe_t no, yes;
  no.answer = false;
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2", probe_kept, &no) == 0);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v3", probe_kept, &yes) == 0);
  CHECK(yes.calls == 0);
  std::string buf;
  CHECK(!(raw_version(f.s, c, false, "k", "", buf).flags & version_key_kept));
  begin_xct(u);
  CHECK(sm1::chain_trylock_row(u, c, "k", sm1::SM_LOCKMODE_KS) == 1);

  REQUIRE(sm1::chain_insert(f.s, c, "j", "w1") == 0);
  REQUIRE(sm1::chain_update(f.s, c, "j", "w2", probe_kept, &yes) == 0);
  CHECK(!(raw_version(f.s, c, false, "j", "", buf).flags & version_key_kept));
  CHECK(sm1::chain_trylock_row(u, c, "j", sm1::SM_LOCKMODE_KS) == 1);
  commit_xct(f.s);
  CHECK(sm1::chain_trylock_row(u, c, "k", sm1::SM_LOCKMODE_KS) == 0);
  commit_xct(u);
}

namespace {

/* The CURR version of key in the chained store c, decoded. */
chain_version_t curr_of(sm1::session_t *s, uint64_t c, const std::string &k) {
  std::string buf;
  return raw_version(s, c, false, k, "", buf);
}

/* Read key in its own read committed transaction: what a reader sees. */
std::string read_one(sm1::session_t *s, uint64_t c, std::string_view k) {
  begin_xct(s);
  std::string v = chain_get(s, c, k);
  commit_xct(s);
  return v;
}

} // namespace

TEST_CASE("the row reaper cuts the chain behind a settled CURR a reader saw") {
  // Verify the row pass of ../GC.md §13.5.
  // 1. Insert k and update it four times: four OLD entries.
  // 2. Read k: the reader queues it, as row_reaps_pending says.
  // 3. Run a pass: it reaps k, no OLD entry is left, and CURR has no
  //    prev and reads the last value.
  // 4. Read k again: with no prev, it is not queued.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  for (const char *v : {"v2", "v3", "v4", "v5"}) {
    chain_put(f.s, c, "k", v, false);
  }
  std::vector<std::string> payloads;
  CHECK(old_entries(f.s, c, &payloads).size() == 4);
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 0);
  CHECK(read_one(f.s, c, "k") == "v5");
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 1);

  CHECK(sm1::row_reap_pass(f.s) == 1);
  payloads.clear();
  CHECK(old_entries(f.s, c, &payloads).empty());
  CHECK(curr_of(f.s, c, "k").prev == 0);
  CHECK(read_one(f.s, c, "k") == "v5");
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 0);
  CHECK(sm1::row_reaps_pending(f.home.env(), "none") == 0);
}

TEST_CASE("compaction cuts the link of a row every snapshot sees") {
  // Verify a compaction clears the prev of a settled CURR, stamped before
  // or not, so that a read of it queues nothing (ISSUE.md 2.32).
  // 1. Update k, and compact: CURR is stamped and has no prev, and no old
  //    version is left.
  // 2. Read k: it is not queued, and a row pass writes nothing.
  // 3. Update k again, and roll back an update over it: the version put
  //    back is stamped, and has a prev.
  // 4. Compact: the prev is gone, and k reads as committed.
  // 5. Update k once more, and roll back an update over that: the
  //    version put back is whole.
  chain_fixture_t f;
  const uint64_t c = mkchain(f.s);
  std::vector<std::string> payloads;
  // 1.
  chain_put(f.s, c, "k", "v1", true);
  chain_put(f.s, c, "k", "v2", false);
  REQUIRE(curr_of(f.s, c, "k").prev != 0);
  REQUIRE(sm1::compact(f.s, c) == 0);
  CHECK(curr_of(f.s, c, "k").prev == 0);
  CHECK((curr_of(f.s, c, "k").flags & version_stamped) != 0);
  CHECK(old_entries(f.s, c, &payloads).empty());
  // 2.
  CHECK(read_one(f.s, c, "k") == "v2");
  CHECK(f.s->db->reaps.size() == 0);
  CHECK(sm1::row_reap_pass(f.s) == 0);
  // 3.
  auto undo_over = [&] {
    begin_xct(f.s);
    const int depth = sm1::savepoint(f.s);
    REQUIRE(depth > 0);
    REQUIRE(sm1::chain_update(f.s, c, "k", "undone") == 0);
    REQUIRE(sm1::rollback(f.s, depth) == 0);
    commit_xct(f.s);
  };
  chain_put(f.s, c, "k", "v3", false);
  undo_over();
  REQUIRE((curr_of(f.s, c, "k").flags & version_stamped) != 0);
  REQUIRE(curr_of(f.s, c, "k").prev != 0);
  // 4.
  REQUIRE(sm1::compact(f.s, c) == 0);
  CHECK(curr_of(f.s, c, "k").prev == 0);
  CHECK(read_one(f.s, c, "k") == "v3");
  CHECK(f.s->db->reaps.size() == 0);
  // 5.
  chain_put(f.s, c, "k", "v4", false);
  undo_over();
  CHECK(read_one(f.s, c, "k") == "v4");
}

TEST_CASE("compaction keeps the link that a snapshot or a repair needs") {
  // Verify a compaction leaves the prev of a CURR that some snapshot does
  // not see, whose writer runs, or whose writer aborted.
  // 1. R takes a snapshot at v1. Commit v2 and v3, and compact: R reads
  //    v1, past two links, by a point read and by a cursor.
  // 2. R ends. W updates k, and compact: k's prev stays while W runs, and
  //    the others read v3.
  // 3. W aborts, and the version it leaves dead keeps its prev through a
  //    compaction. k reads v3, before GC puts it back and after.
  // 4. Commit another key, so that the watermark passes the repair, and
  //    compact: k's prev is gone, and no old version is left.
  chain_fixture_t f;
  const uint64_t c = mkchain(f.s);
  std::vector<std::string> payloads;
  // 1.
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *r = f.open();
  begin_xct(r, sm1::xctlevel_t::repeatable_read);
  REQUIRE(chain_get(r, c, "k") == "v1");
  chain_put(f.s, c, "k", "v2", false);
  chain_put(f.s, c, "k", "v3", false);
  REQUIRE(sm1::compact(f.s, c) == 0);
  CHECK(curr_of(f.s, c, "k").prev != 0);
  CHECK(chain_get(r, c, "k") == "v1");
  sm1::scan_t *scan = nullptr;
  REQUIRE(sm1::chain_scan(r, c, nullptr, 0, 0, nullptr, 0, 0, scan) == 0);
  std::string_view k, v;
  REQUIRE(sm1::scannxt(scan, k, v) == 0);
  CHECK(v == "v1");
  sm1::scanend(scan);
  commit_xct(r);
  // 2.
  sm1::session_t *w = f.open();
  begin_xct(w);
  REQUIRE(sm1::chain_update(w, c, "k", "w") == 0);
  REQUIRE(sm1::compact(f.s, c) == 0);
  CHECK(curr_of(f.s, c, "k").prev != 0);
  CHECK(read_one(f.s, c, "k") == "v3");
  // 3. gc_run_mu keeps the GC worker from the repair until the checks.
  {
    std::lock_guard<std::mutex> no_gc(f.s->db->gc_run_mu);
    REQUIRE(sm1::abort(w) == 0);
    REQUIRE(sm1::compact(f.s, c) == 0);
    CHECK(read_one(f.s, c, "k") == "v3");
  }
  gc_run_once(f.s->db);
  CHECK(read_one(f.s, c, "k") == "v3");
  // 4.
  chain_put(f.s, c, "other", "o1", true);
  REQUIRE(sm1::compact(f.s, c) == 0);
  CHECK(curr_of(f.s, c, "k").prev == 0);
  CHECK(old_entries(f.s, c, &payloads).empty());
  CHECK(read_one(f.s, c, "k") == "v3");
}

TEST_CASE("the row reaper leaves a chain a snapshot still needs") {
  // Verify that a CURR not settled is skipped, and reaped once it is.
  // 1. A repeatable read reader t reads k = v1, holding W back.
  // 2. Update k twice, then read it in another transaction: not queued,
  //    as CURR committed above W (../GC.md §13.5).
  // 3. A pass reaps nothing, and t still reads v1 through the chain.
  // 4. t ends. Read k again: queued, and a pass reaps it.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");
  chain_put(f.s, c, "k", "v2", false);
  chain_put(f.s, c, "k", "v3", false);
  CHECK(read_one(f.s, c, "k") == "v3");
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 0);
  CHECK(sm1::row_reap_pass(f.s) == 0);
  CHECK(chain_get(t, c, "k") == "v1");
  commit_xct(t);

  CHECK(read_one(f.s, c, "k") == "v3");
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 1);
  CHECK(sm1::row_reap_pass(f.s) == 1);
  std::vector<std::string> payloads;
  CHECK(old_entries(f.s, c, &payloads).empty());
}

TEST_CASE("a reader queues a key only once its CURR is settled") {
  // Verify the reader's push tests CURR against the cached watermark, in
  // a point read and in a cursor alike (../GC.md §13.5).
  // 1. A repeatable read reader t reads k, holding W back.
  // 2. Update k twice. A point read and a cursor of another session see
  //    CURR, which committed above W: nothing is queued.
  // 3. t ends, and W moves up.
  // 4. A cursor of another session sees CURR, now settled: k is queued.
  // 5. A pass reaps k.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "v1");
  chain_put(f.s, c, "k", "v2", false);
  chain_put(f.s, c, "k", "v3", false);
  CHECK(read_one(f.s, c, "k") == "v3");
  begin_xct(f.s);
  CHECK(chain_rows(f.s, c, nullptr, 0, nullptr, 0) ==
        std::vector<std::string>{"k=v3"});
  commit_xct(f.s);
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 0);
  commit_xct(t);

  begin_xct(f.s);
  CHECK(chain_rows(f.s, c, nullptr, 0, nullptr, 0) ==
        std::vector<std::string>{"k=v3"});
  commit_xct(f.s);
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 1);
  CHECK(sm1::row_reap_pass(f.s) == 1);
}

TEST_CASE("a key with no chain, a reader's own write and a temporary store "
          "are not queued") {
  // Verify the reader's push of ../GC.md §13.5 queues nothing it need not.
  // 1. Insert k and read it: no prev, not queued.
  // 2. Update k and read it in the same transaction: the reader's own
  //    version, not queued.
  // 3. In a temporary chained store, update a key and read it: not
  //    queued.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  CHECK(read_one(f.s, c, "k") == "v1");
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 0);
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  CHECK(chain_get(f.s, c, "k") == "v2");
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 0);
  commit_xct(f.s);

  uint64_t tmp = 0;
  begin_xct(f.s);
  REQUIRE(sm1::mkstore(f.s, tmp, true, true) == 0);
  REQUIRE(sm1::chain_insert(f.s, tmp, "t", "w1") == 0);
  commit_xct(f.s);
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, tmp, "t", "w2") == 0);
  commit_xct(f.s);
  CHECK(read_one(f.s, tmp, "t") == "w2");
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 0);
}

TEST_CASE("a writer that aborts after a reap puts the reaped version back") {
  // Verify the repair of ../GC.md §13.3 part 4 after a row pass.
  // 1. Update k, read it, and reap it: CURR has no prev.
  // 2. Update k again, uncommitted, then abort.
  // 3. A read sees the reaped version, whose OLD copy the writer made.
  // 4. A pass with stop set reaps nothing, and leaves the queue taken.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  chain_put(f.s, c, "k", "v2", false);
  CHECK(read_one(f.s, c, "k") == "v2");
  REQUIRE(sm1::row_reap_pass(f.s) == 1);
  begin_xct(f.s);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v3") == 0);
  REQUIRE(sm1::abort(f.s) == 0);
  CHECK(read_one(f.s, c, "k") == "v2");

  chain_put(f.s, c, "k", "v4", false);
  CHECK(read_one(f.s, c, "k") == "v4");
  std::atomic<bool> stop{true};
  CHECK(sm1::row_reap_pass(f.s, &stop) == 0);
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 0);
}

TEST_CASE("the row reaper writes CURR again stamped with its commit_ts") {
  // Verify CURR outlives its writer's status record once reaped: a CF:txn
  // sweep that stamped the stored CURR deletes the record, so the copy the
  // reaper writes must carry the stamp itself (../GC.md §1, §13.5).
  // 1. Insert k and update it: with no compaction, CURR is unstamped.
  // 2. Note its writer's commit_ts from the status record.
  // 3. Read k and reap it.
  // 4. CURR is stamped with that commit_ts, has no prev, and reads v2.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  chain_put(f.s, c, "k", "v2", false);
  chain_version_t before = curr_of(f.s, c, "k");
  REQUIRE(!(before.flags & version_stamped));
  uint64_t ts = 0;
  REQUIRE(XCT_COMMITTED == xct_status(f.s->db, before.xid, &ts));

  CHECK(read_one(f.s, c, "k") == "v2");
  REQUIRE(sm1::row_reap_pass(f.s) == 1);
  chain_version_t after = curr_of(f.s, c, "k");
  CHECK((after.flags & version_stamped));
  CHECK(after.commit_ts == ts);
  CHECK(after.prev == 0);
  CHECK(read_one(f.s, c, "k") == "v2");
}

#ifndef NDEBUG
namespace {

/* What the sweep started in the reap hook returned; -2 before it ran. */
std::atomic<int64_t> g_hook_sweep{-2};

/*
 * A reap hook that starts a CF:txn sweep where a race would run it. The
 * reaper has the key's latch, so the test holds gc_run_mu from before.
 */
void sweep_in_reap(db_t *db) { g_hook_sweep = gc_sweep_txn(db, true, true); }

/* Empty the commit cache, as eviction or a restart would. */
void evict_commit_cache(db_t *db) {
  std::lock_guard<std::mutex> guard(db->txn_mu);
  for (db_t::cache_slot_t &slot : db->cache) {
    slot.xid = 0;
  }
}

/*
 * End the pending sweep, unless the database's own GC thread has ended it
 * first, and empty the commit cache. Then nothing knows writer, a
 * transaction that committed: neither a status record nor the cache.
 */
void finish_sweep(db_t *db, uint64_t writer) {
  REQUIRE(gc_sweep_txn(db, false) >= 0);
  evict_commit_cache(db);
  uint64_t ts;
  CHECK(xct_status(db, writer, &ts) == XCT_DEAD);
}

} // namespace

TEST_CASE(
    "a CF:txn sweep that overlaps a reap leaves the reaped row readable") {
  // Verify the race a review found: a sweep run between the reaper's read
  // of CURR's status and its write, then the status record deleted and the
  // commit cache emptied (../GC.md §1, §13.5).
  // 1. Insert k and update it four times: CURR is unstamped, with a chain.
  // 2. Read k, so that it is queued.
  // 3. Reap, with the hook starting a sweep at the race point: the sweep
  //    stamps the stored CURR, and waits for the reaper's read epoch.
  // 4. After the pass, finish the sweep: it deletes the status records.
  // 5. Empty the commit cache, and read k: it is v5, not gone.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  for (const char *v : {"v2", "v3", "v4", "v5"}) {
    chain_put(f.s, c, "k", v, false);
  }
  chain_version_t v5 = curr_of(f.s, c, "k");
  REQUIRE(!(v5.flags & version_stamped));
  CHECK(read_one(f.s, c, "k") == "v5");

  g_hook_sweep = -2;
  g_reap_hook = sweep_in_reap;
  int64_t reaped;
  {
    // For the hook's sweep: before the key's latch, as a GC run has it.
    std::lock_guard<std::mutex> run(f.s->db->gc_run_mu);
    reaped = sm1::row_reap_pass(f.s);
  }
  g_reap_hook = nullptr;
  REQUIRE(reaped == 1);
  CHECK(g_hook_sweep == 0);
  finish_sweep(f.s->db, v5.xid);
  CHECK(read_one(f.s, c, "k") == "v5");
}

namespace {

/* What the hook of a copy does, and what its sweep returned. */
bool g_copy_sweeps = false;
bool g_copy_evicts = false;
std::atomic<int64_t> g_copy_sweep{-2};

/*
 * Simulate a sweep and cache eviction at a copy. The sweep can stay
 * pending while a rollback holds its read epoch. The write has the key's
 * latch, so the test holds gc_run_mu from before.
 */
void sweep_in_copy(db_t *db) {
  g_copy_hook = nullptr;
  if (g_copy_sweeps) {
    g_copy_sweep = gc_sweep_txn(db, true, true);
  }
  if (g_copy_evicts) {
    evict_commit_cache(db);
  }
}

/*
 * Update k to value in s's transaction, or erase it with none, with the
 * hook between the write's read of k and its copy.
 */
void write_past_sweep(sm1::session_t *s, uint64_t c, bool sweeps, bool evicts,
                      const char *value = "v2") {
  g_copy_sweeps = sweeps;
  g_copy_evicts = evicts;
  g_copy_sweep = -2;
  g_copy_hook = sweep_in_copy;
  int rc;
  {
    // For the hook's sweep: before the key's latch, as a GC run has it.
    std::lock_guard<std::mutex> run(s->db->gc_run_mu);
    rc = value ? sm1::chain_update(s, c, "k", value)
               : sm1::chain_erase(s, c, "k");
  }
  const bool ran = nullptr == g_copy_hook;
  g_copy_hook = nullptr;
  REQUIRE_MESSAGE(rc == 0, sm1::errmsg());
  REQUIRE(ran);
  // The sweep did not wait for the write: it deleted the status records.
  if (sweeps) {
    CHECK(g_copy_sweep > 0);
  }
}

/*
 * Take the stamp off the OLD version of k whose payload is payload, written
 * by xid, as a database written before a write stamped its copies may hold.
 */
void unstamp_old(sm1::session_t *s, uint64_t c, const std::string &payload,
                 uint64_t xid) {
  std::string buf;
  chain_version_t v = raw_version(s, c, true, "k", payload, buf);
  REQUIRE((v.flags & version_stamped));
  v.flags &= ~version_stamped;
  v.xid = xid;
  // An OLD version's id is the prev of the CURR over it.
  const uint64_t id = curr_of(s, c, "k").prev;
  REQUIRE(id != 0);
  store_t st = db_store(s->db, c);
  REQUIRE(st.rdb
              ->Put(rocksdb::WriteOptions(), st.cf, old_key(id),
                    chain_value(v, true))
              .ok());
}

} // namespace

TEST_CASE("a rollback stamps both copies of the version it puts back, or "
          "fails in doubt") {
  // Verify that a rollback to a savepoint that puts back an unstamped OLD
  // version, as an older database may hold, stamps it in CURR and in the
  // unlinked OLD entry a reader may be on its way to; and that it fails,
  // and leaves the chain, if the writer's status cannot be read (ISSUE.md
  // 1.91).
  // 1. Insert k = v1 and commit. Past a savepoint, update k to v2, and
  //    take the stamp off v1's copy in OLD.
  // 2. Roll back: v1 is stamped in CURR and in OLD, with one commit_ts.
  // 3. Or damage the writer's status record, and empty the commit cache:
  //    the rollback fails, and CURR still holds v2.
  // 4. Mend the record: once the transaction has aborted, k is v1.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  // 1.
  chain_put(f.s, c, "k", "v1", true);
  const uint64_t writer = curr_of(f.s, c, "k").xid;
  uint64_t commit_ts = 0;
  REQUIRE(xct_status(f.s->db, writer, &commit_ts) == XCT_COMMITTED);
  begin_xct(f.s);
  const int depth = sm1::savepoint(f.s);
  REQUIRE(depth > 0);
  REQUIRE(sm1::chain_update(f.s, c, "k", "v2") == 0);
  unstamp_old(f.s, c, "v1", writer);
  std::string payload;

  SUBCASE("the status is read") {
    // 2.
    REQUIRE(sm1::rollback(f.s, depth) == 0);
    chain_version_t v = curr_of(f.s, c, "k", &payload);
    CHECK(payload == "v1");
    CHECK((v.flags & version_stamped));
    CHECK(v.commit_ts == commit_ts);
    std::string buf;
    v = raw_version(f.s, c, true, "k", "v1", buf);
    CHECK((v.flags & chain_unlinked));
    CHECK((v.flags & version_stamped));
    CHECK(v.commit_ts == commit_ts);
    commit_xct(f.s);
  }
  SUBCASE("the status cannot be read") {
    // 3.
    rocksdb::DB *rdb = f.s->db->rdb;
    std::string key, record;
    std::unique_ptr<rocksdb::Iterator> it(
        rdb->NewIterator(rocksdb::ReadOptions(), f.s->db->cf_txn));
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      if (it->value().size() >= 17 &&
          sm0::get_be64(it->value().data() + 9) == commit_ts) {
        key = it->key().ToString();
        record = it->value().ToString();
      }
    }
    REQUIRE(!key.empty());
    auto put = [&](const std::string &value) {
      REQUIRE(
          rdb->Put(rocksdb::WriteOptions(), f.s->db->cf_txn, key, value).ok());
    };
    put("x");
    evict_commit_cache(f.s->db);
    CHECK(sm1::rollback(f.s, depth) == -1);
    curr_of(f.s, c, "k", &payload);
    CHECK(payload == "v2");
    // 4.
    put(record);
    REQUIRE(sm1::abort(f.s) == 0);
    CHECK(read_one(f.s, c, "k") == "v1");
  }
  SUBCASE("a sweep waits for rollback to resolve the OLD version") {
    // Verify that rollback keeps the writer's status until it stamps v1.
    // 1. Start a sweep after rollback reads OLD.
    // 2. Evict the writer before rollback checks its status.
    // 3. Check that the sweep waits for the read epoch to end.
    // 4. Finish the sweep after rollback returns.
    // 5. Evict the writer again.
    // 6. Read v1 without the writer's status record or cache entry.
    g_copy_sweeps = true;
    g_copy_evicts = true;
    g_copy_sweep = -2;
    g_copy_hook = sweep_in_copy;
    int rc;
    {
      // For the hook's sweep: before the key's latch, as a GC run has it.
      std::lock_guard<std::mutex> run(f.s->db->gc_run_mu);
      rc = sm1::rollback(f.s, depth);
    }
    g_copy_hook = nullptr;
    REQUIRE_MESSAGE(0 == rc, sm1::errmsg());
    CHECK(0 == g_copy_sweep.load());
    finish_sweep(f.s->db, writer);
    commit_xct(f.s);
    CHECK("v1" == read_one(f.s, c, "k"));
  }
}

TEST_CASE("a write over a moved-in version stamps its copy with the move's "
          "commit") {
  // Verify that the two timestamps of a moved-in version stay apart: a
  // write judges conflicts by the version under it, but stamps its copy
  // with the move's own commit_ts (ISSUE.md 1.91).
  // 1. Insert k and delete it, each committed.
  // 2. Begin t at repeatable read: its snapshot sees the delete.
  // 3. Move a row into k, and commit.
  // 4. Update k in t: no conflict, as the move changed no row. The write
  //    says that it went over a moved-in version.
  // 5. The copy in OLD carries the move's commit_ts.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  // 1.
  chain_put(f.s, c, "k", "v1", true);
  begin_xct(f.s);
  REQUIRE(sm1::chain_erase(f.s, c, "k") == 0);
  commit_xct(f.s);
  // 2.
  sm1::session_t *t = f.open();
  begin_xct(t, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(t, c, "k") == "-");
  // 3.
  begin_xct(f.s);
  REQUIRE_MESSAGE(sm1::chain_insert_moved_in(f.s, c, "k", "m1") == 0,
                  sm1::errmsg());
  commit_xct(f.s);
  uint64_t moved_ts = 0;
  REQUIRE(xct_status(f.s->db, curr_of(f.s, c, "k").xid, &moved_ts) ==
          XCT_COMMITTED);
  // 4.
  REQUIRE_MESSAGE(sm1::chain_update(t, c, "k", "v2") == 0, sm1::errmsg());
  CHECK(sm1::wrote_over_moved_in(t));
  commit_xct(t);
  // 5.
  std::string buf;
  chain_version_t copy = raw_version(f.s, c, true, "k", "m1", buf);
  CHECK((copy.flags & version_stamped));
  CHECK(copy.commit_ts == moved_ts);
  CHECK(read_one(f.s, c, "k") == "v2");
}

TEST_CASE("a CF:txn sweep that overlaps an update leaves the committed row "
          "readable") {
  // Verify that the version an update moves to OLD keeps its commit, when
  // a sweep runs between the update's read of it and its copy (ISSUE.md
  // 1.91). The copy goes in after the sweep's pass, so nothing stamps it.
  // 1. Insert k = v1 and commit: CURR is v1, unstamped.
  // 2. Update k to v2, with the hook at the race point: a whole sweep
  //    stamps the stored v1 and deletes its writer's status record, and
  //    the writer leaves the commit cache.
  // 3. The update commits: a snapshot older than it reads v1.
  // 4. Or the update aborts: k is v1 to everyone, also once a compaction
  //    and a GC run have put the chain back.
  // 5. Or it is undone by a rollback to a savepoint: the same.
  // 6. Or it is a delete, and aborts: the same.
  // 7. Or CURR held a dead v0 over v1, unstamped in OLD: the write copies
  //    v1 there again, and aborts: the same.
  // 8. Controls: with the sweep alone, or the eviction alone, v1 stays.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  // 1.
  chain_put(f.s, c, "k", "v1", true);
  REQUIRE(!(curr_of(f.s, c, "k").flags & version_stamped));
  sm1::session_t *t = f.open();

  SUBCASE("the update commits, and an older snapshot reads") {
    // 2. and 3.
    begin_xct(t, sm1::xctlevel_t::repeatable_read);
    CHECK(chain_get(t, c, "k") == "v1");
    begin_xct(f.s);
    write_past_sweep(f.s, c, true, true);
    commit_xct(f.s);
    CHECK(chain_get(t, c, "k") == "v1");
    commit_xct(t);
    CHECK(read_one(t, c, "k") == "v2");
  }
  SUBCASE("the update aborts") {
    // 2. and 4.
    begin_xct(f.s);
    write_past_sweep(f.s, c, true, true);
    REQUIRE(sm1::abort(f.s) == 0);
    CHECK(read_one(t, c, "k") == "v1");
    compact_chain(f.s, c);
    gc_run_once(f.s->db);
    CHECK(read_one(t, c, "k") == "v1");
  }
  SUBCASE("the update is undone by a rollback to a savepoint") {
    // 2. and 5.
    begin_xct(f.s);
    const int depth = sm1::savepoint(f.s);
    REQUIRE(depth > 0);
    write_past_sweep(f.s, c, true, true);
    REQUIRE(sm1::rollback(f.s, depth) == 0);
    commit_xct(f.s);
    CHECK(read_one(t, c, "k") == "v1");
    compact_chain(f.s, c);
    gc_run_once(f.s->db);
    CHECK(read_one(t, c, "k") == "v1");
  }
  SUBCASE("a delete aborts") {
    // 6.
    begin_xct(f.s);
    write_past_sweep(f.s, c, true, true, nullptr);
    CHECK(chain_get(f.s, c, "k") == "-");
    REQUIRE(sm1::abort(f.s) == 0);
    CHECK(read_one(t, c, "k") == "v1");
    compact_chain(f.s, c);
    gc_run_once(f.s->db);
    CHECK(read_one(t, c, "k") == "v1");
  }
  SUBCASE("the update is over a dead version, and aborts") {
    // 7.
    const uint64_t writer = curr_of(f.s, c, "k").xid;
    begin_xct(f.s);
    REQUIRE(sm1::chain_update(f.s, c, "k", "v0") == 0);
    REQUIRE(sm1::abort(f.s) == 0);
    unstamp_old(f.s, c, "v1", writer);
    begin_xct(f.s);
    write_past_sweep(f.s, c, true, true);
    std::string buf;
    CHECK((raw_version(f.s, c, true, "k", "v1", buf).flags & version_stamped));
    REQUIRE(sm1::abort(f.s) == 0);
    CHECK(read_one(t, c, "k") == "v1");
  }
  SUBCASE("a sweep alone does no harm: the commit cache answers") {
    // 8.
    begin_xct(f.s);
    write_past_sweep(f.s, c, true, false);
    REQUIRE(sm1::abort(f.s) == 0);
    evict_commit_cache(f.s->db);
    CHECK(read_one(t, c, "k") == "v1");
  }
  SUBCASE("an eviction alone does no harm: the status record answers") {
    // 8.
    begin_xct(f.s);
    write_past_sweep(f.s, c, false, true);
    REQUIRE(sm1::abort(f.s) == 0);
    evict_commit_cache(f.s->db);
    CHECK(read_one(t, c, "k") == "v1");
  }
}

namespace {

/* The store a reap hook's drop drops, and the session that drops it. */
std::atomic<uint64_t> g_hook_drop_store{0};
sm1::session_t *g_hook_dropper = nullptr;
std::thread g_hook_drop;
/* Set once the hook's drop has dropped; read when the hook ends. */
std::atomic<bool> g_hook_dropped{false};
bool g_dropped_in_hook = false;

/*
 * A reap hook that drops the store from another session where a race
 * would, between the reap's read and its write, and gives the drop a
 * while to go through before the reap goes on.
 */
void drop_in_reap(db_t *) {
  g_hook_drop = std::thread([] {
    begin_xct(g_hook_dropper);
    REQUIRE(sm1::rmstore(g_hook_dropper, g_hook_drop_store.load()) == 0);
    g_hook_dropped = true;
    commit_xct(g_hook_dropper);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  g_dropped_in_hook = g_hook_dropped.load();
}

} // namespace

TEST_CASE("a drop of a store waits for a reap that holds its IX") {
  // Verify a reap and a drop of its store never meet: the drop's X waits
  // for the pass's IX on the store, so the reap's write never goes to a
  // dropped CF, which would stop RocksDB taking any write.
  // 1. Make stores c and other; insert k in c, update it, and read it to
  //    queue it.
  // 2. Reap, with the hook starting a drop of c in another session between
  //    the read and the write: the drop has not returned when the hook ends.
  // 3. Confirm the pass reaped k, and the drop then commits.
  // 4. Run GC: c's CF is gone, and an insert into other commits.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  uint64_t other = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  chain_put(f.s, c, "k", "v2", false);
  CHECK(read_one(f.s, c, "k") == "v2");

  g_hook_drop_store = c;
  g_hook_dropper = f.open();
  g_hook_dropped = false;
  g_reap_hook = drop_in_reap;
  int64_t reaped = sm1::row_reap_pass(f.s);
  g_reap_hook = nullptr;
  g_hook_drop.join();
  CHECK_FALSE(g_dropped_in_hook);
  CHECK(reaped == 1);
  CHECK(g_hook_dropped.load());

  gc_run_once(f.s->db);
  CHECK(db_store(f.s->db, c).cf == nullptr);
  chain_put(f.s, other, "j", "w", true);
  sm1::closedb(g_hook_dropper);
}

TEST_CASE("a reap passes over a store being dropped, and one dropped") {
  // Verify the row reaper writes nothing to a store whose drop holds X,
  // or has committed, and the database still takes writes.
  // 1. Make stores c and other; insert k in c, update it, and read it to
  //    queue it.
  // 2. Session d drops c and holds its X: a pass reaps nothing.
  // 3. Read k again to queue it; reader r begins and reads k, so its
  //    snapshot keeps c's CF; d commits: a pass reaps nothing, as c's
  //    catalog row is gone, though its CF is not.
  // 4. r ends, and GC runs: c's CF is gone, and an insert into other
  //    commits.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  uint64_t other = mkchain(f.s);
  chain_put(f.s, c, "k", "v1", true);
  chain_put(f.s, c, "k", "v2", false);
  CHECK(read_one(f.s, c, "k") == "v2");

  sm1::session_t *d = f.open();
  begin_xct(d);
  REQUIRE(sm1::rmstore(d, c) == 0);
  CHECK(sm1::row_reap_pass(f.s) == 0);

  CHECK(read_one(f.s, c, "k") == "v2");
  CHECK(sm1::row_reaps_pending(f.home.env(), "db") == 1);
  sm1::session_t *r = f.open();
  begin_xct(r, sm1::xctlevel_t::repeatable_read);
  CHECK(chain_get(r, c, "k") == "v2");
  commit_xct(d);
  CHECK(db_store(f.s->db, c).cf != nullptr);
  CHECK(sm1::row_reap_pass(f.s) == 0);
  commit_xct(r);
  sm1::closedb(r);

  gc_run_once(f.s->db);
  CHECK(db_store(f.s->db, c).cf == nullptr);
  chain_put(f.s, other, "j", "w", true);
  sm1::closedb(d);
}
#endif

TEST_CASE("the row reaper reaps beside writers and readers of the same keys") {
  // Verify the row pass races nothing it shares keys with (../GC.md
  // §13.5), for the thread sanitizer (make tsan) as for a plain build.
  // 1. Insert 8 keys. Two writers each own 4, and update each of them 150
  //    times, a value k<i>:<n> with n rising for its key.
  // 2. Two readers at read committed read keys at random, which queues
  //    them: each value is its key's, and n never goes back.
  // 3. A repeatable read reader reads every key, waits, and reads them
  //    again: the same values, as a pass spares a chain it needs.
  // 4. A reaper thread runs passes on a session of its own, as the pool
  //    does, until the others end. Readers queue only a settled CURR, and
  //    none settles while the writers run, so the readers and the reaper
  //    go on for 100 ms after the writers end: it reaps some keys then.
  // 5. After all end, every key is read and a last pass runs: no OLD
  //    entry is left, and each key reads its writer's last value.
  chain_fixture_t f;
  uint64_t c = mkchain(f.s);
  constexpr int keys = 8, writes = 300;
  auto key_of = [](int i) { return "k" + std::to_string(i); };
  for (int i = 0; i < keys; i++) {
    chain_put(f.s, c, key_of(i), key_of(i) + ":0", true);
  }
  std::atomic<bool> writing{true}, stop{false};
  std::atomic<int> errors{0};
  std::atomic<int64_t> reaped{0};
  std::vector<int> last_n(keys, 0);
  auto fail = [&](const char *) { errors++; };
  auto value_n = [&](int i, std::string_view v) {
    std::string prefix = key_of(i) + ":";
    if (v.substr(0, prefix.size()) != prefix) {
      return -1;
    }
    return atoi(std::string(v.substr(prefix.size())).c_str());
  };
  std::vector<std::thread> threads;
  for (int w = 0; w < 2; w++) {
    sm1::session_t *s = f.open();
    threads.emplace_back([&, s, w] {
      for (int n = 1; n <= writes / 2; n++) {
        for (int i = w; i < keys; i += 2) {
          if (0 != sm1::begin(s, sm1::xctlevel_t::read_committed) ||
              0 != sm1::chain_update(s, c, key_of(i),
                                     key_of(i) + ":" + std::to_string(n)) ||
              0 != sm1::commit(s)) {
            fail("write");
            sm1::abort(s);
          }
        }
      }
      // The final value of each of its keys, read after all end.
      for (int i = w; i < keys; i += 2) {
        last_n[i] = writes / 2;
      }
    });
  }
  for (int r = 0; r < 2; r++) {
    sm1::session_t *s = f.open();
    threads.emplace_back([&, s, r] {
      std::vector<int> seen(keys, 0);
      for (unsigned i = r; writing.load(); i = i * 5 + 3) {
        int k = static_cast<int>(i % keys);
        std::string_view v;
        if (0 != sm1::begin(s, sm1::xctlevel_t::read_committed) ||
            0 != sm1::chain_read(s, c, key_of(k), v)) {
          fail("read");
          sm1::abort(s);
          continue;
        }
        int n = value_n(k, v);
        if (n < seen[k]) {
          fail("went back");
        }
        seen[k] = n;
        sm1::commit(s);
      }
    });
  }
  {
    sm1::session_t *s = f.open();
    threads.emplace_back([&, s] {
      while (writing.load()) {
        std::vector<std::string> first(keys);
        if (0 != sm1::begin(s, sm1::xctlevel_t::repeatable_read)) {
          fail("begin");
          continue;
        }
        for (int i = 0; i < keys; i++) {
          std::string_view v;
          if (0 != sm1::chain_read(s, c, key_of(i), v)) {
            fail("snapshot read");
          }
          first[i] = std::string(v);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        for (int i = 0; i < keys; i++) {
          std::string_view v;
          if (0 != sm1::chain_read(s, c, key_of(i), v) || v != first[i]) {
            fail("snapshot moved");
          }
        }
        sm1::commit(s);
      }
    });
  }
  sm1::session_t *rs = f.open();
  std::thread reaper([&] {
    while (!stop.load()) {
      int64_t n = sm1::row_reap_pass(rs, &stop);
      if (n < 0) {
        fail("pass");
      } else {
        reaped += n;
      }
      std::this_thread::yield();
    }
  });
  threads[0].join();
  threads[1].join();
  // The writers' CURR versions settle once the older snapshots end.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  writing = false;
  for (size_t i = 2; i < threads.size(); i++) {
    threads[i].join();
  }
  stop = true;
  reaper.join();
  CHECK(errors.load() == 0);
  CHECK(reaped.load() > 0);

  for (int i = 0; i < keys; i++) {
    CHECK(read_one(f.s, c, key_of(i)) ==
          key_of(i) + ":" + std::to_string(last_n[i]));
  }
  REQUIRE(sm1::row_reap_pass(f.s) >= 0);
  std::vector<std::string> payloads;
  CHECK(old_entries(f.s, c, &payloads).empty());
}

TEST_CASE("compaction cuts links beside writers, aborts, snapshots and the "
          "row reaper") {
  // Verify no reader loses a version to a link that compaction cuts, for
  // the thread sanitizer as for a plain build (ISSUE.md 2.32).
  // 1. Insert 4 keys. Two writers each own 2, and update each of them 200
  //    times. Each third update aborts, or rolls back to a savepoint.
  // 2. A thread compacts the store without a pause, and another runs row
  //    passes.
  // 3. A repeatable read reader reads every key, yields, and reads them
  //    again: a committed value, and the same one.
  // 4. After all end, run GC, commit another key, so that the watermark
  //    passes the repairs, and compact: each key reads its last committed
  //    value, no key has a prev, and no old version is left.
  chain_fixture_t f;
  const uint64_t c = mkchain(f.s);
  constexpr int keys = 4, writes = 200;
  auto key_of = [](int i) { return "k" + std::to_string(i); };
  for (int i = 0; i < keys; i++) {
    chain_put(f.s, c, key_of(i), "0", true);
  }
  std::atomic<bool> stop{false};
  std::atomic<int> errors{0};
  auto must = [&](bool ok) { errors += ok ? 0 : 1; };
  // 1.
  std::vector<std::thread> writers;
  for (int w = 0; w < 2; w++) {
    writers.emplace_back([&, s = f.open(), w] {
      for (int n = 1; n <= writes; n++) {
        for (int i = w; i < keys; i += 2) {
          const std::string key = key_of(i);
          must(0 == sm1::begin(s, sm1::xctlevel_t::read_committed));
          if (0 != n % 3) {
            must(0 == sm1::chain_update(s, c, key, std::to_string(n)));
            must(0 == sm1::commit(s));
          } else if (0 == n % 2) {
            must(0 == sm1::chain_update(s, c, key, "aborted"));
            must(0 == sm1::abort(s));
          } else {
            const int depth = sm1::savepoint(s);
            must(0 == sm1::chain_update(s, c, key, "rolled back"));
            must(0 == sm1::rollback(s, depth));
            must(0 == sm1::commit(s));
          }
        }
      }
    });
  }
  // 2.
  std::vector<std::thread> others;
  others.emplace_back([&, s = f.open()] {
    while (!stop) {
      must(0 == sm1::compact(s, c));
    }
  });
  others.emplace_back([&, s = f.open()] {
    while (!stop) {
      must(0 <= sm1::row_reap_pass(s));
      std::this_thread::yield();
    }
  });
  // 3.
  others.emplace_back([&, s = f.open()] {
    while (!stop) {
      must(0 == sm1::begin(s, sm1::xctlevel_t::repeatable_read));
      std::string first[keys];
      std::string_view v;
      for (int i = 0; i < keys; i++) {
        must(0 == sm1::chain_read(s, c, key_of(i), v));
        first[i] = std::string(v);
        must(!v.empty() && v.find_first_not_of("0123456789") == v.npos);
      }
      std::this_thread::yield();
      for (int i = 0; i < keys; i++) {
        must(0 == sm1::chain_read(s, c, key_of(i), v) && v == first[i]);
      }
      must(0 == sm1::commit(s));
    }
  });
  for (std::thread &t : writers) {
    t.join();
  }
  stop = true;
  for (std::thread &t : others) {
    t.join();
  }
  CHECK(errors == 0);
  // 4.
  gc_run_once(f.s->db);
  chain_put(f.s, c, "other", "o", true);
  REQUIRE(sm1::compact(f.s, c) == 0);
  for (int i = 0; i < keys; i++) {
    CHECK(read_one(f.s, c, key_of(i)) == std::to_string(writes));
    CHECK(curr_of(f.s, c, key_of(i)).prev == 0);
  }
  std::vector<std::string> payloads;
  CHECK(old_entries(f.s, c, &payloads).empty());
}

TEST_CASE("an entry's value over sm1::max_datalen is refused, with its row") {
  // Verify the value limit on the entries of a chained insert, as on every
  // other write (ISSUE.md 1.40).
  // 1. Insert a row with a good entry, and one whose value is a byte over
  //    the limit, by chain_insert and by chain_insert_new. Both fail with
  //    SM_ERR_INVALID.
  // 2. Neither the row nor the good entry is there, and the transaction
  //    goes on: a row with an entry of exactly the limit goes in.
  // 3. After the commit, the entry reads back whole.
  chain_fixture_t f;
  const uint64_t c = mkchain(f.s);
  begin_xct(f.s);
  std::vector<sm1::put_t> entries = {
      {c, "small", "v"}, {c, "big", std::string(sm1::max_datalen + 1, 'x')}};
  // 1.
  CHECK(sm1::chain_insert(f.s, c, "k", "row", &entries) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm1::chain_insert_new(f.s, c, "k", "row", &entries) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  // 2.
  std::string_view data;
  CHECK(sm1::chain_read(f.s, c, "k", data) == 1);
  CHECK(sm1::read(f.s, c, "small", data) == 1);
  entries[1].value.pop_back();
  REQUIRE_MESSAGE(sm1::chain_insert(f.s, c, "k", "row", &entries) == 0,
                  sm1::errmsg());
  commit_xct(f.s);
  // 3.
  begin_xct(f.s);
  REQUIRE(sm1::read(f.s, c, "big", data) == 0);
  CHECK((data == entries[1].value));
  commit_xct(f.s);
}

TEST_CASE("an entry of a store with no column family says so") {
  // Verify a chained insert whose entry's store has lost its column family
  // sets an error of its own (ISSUE.md 1.40).
  // 1. Make two stores. Take the handle of the second's column family out
  //    of the map of stores, as if it were missing.
  // 2. Make a call fail with another error, then insert a row with an
  //    entry of the second store: it fails with SM_ERR_CORRUPT, not with
  //    the error before it.
  // 3. Put the handle back: the insert goes in.
  chain_fixture_t f;
  const uint64_t c = mkchain(f.s), e = mkchain(f.s);
  db_t *db = f.s->db;
  // Give the store e the column family cf, and tell the sessions.
  auto set_cf = [&](rocksdb::ColumnFamilyHandle *cf) {
    std::unique_lock<std::shared_mutex> guard(db->store_mu);
    std::swap(cf, db->stores.at(e).cf);
    db->stores_version.fetch_add(1, std::memory_order_release);
    return cf;
  };
  // 1.
  rocksdb::ColumnFamilyHandle *cf = set_cf(nullptr);
  begin_xct(f.s);
  // 2.
  std::string_view data;
  REQUIRE(sm1::chain_read(f.s, 999999, "k", data) == -1);
  REQUIRE(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  const std::vector<sm1::put_t> entries = {{e, "x", "v"}};
  CHECK(sm1::chain_insert(f.s, c, "k", "row", &entries) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  // 3.
  set_cf(cf);
  REQUIRE_MESSAGE(sm1::chain_insert(f.s, c, "k", "row", &entries) == 0,
                  sm1::errmsg());
  commit_xct(f.s);
}

TEST_CASE("an id of an old version is not used again after a reopen") {
  // Verify that the reaper of one row leaves another row's old version
  // alone, after compaction dropped the newest old versions and the
  // database was opened again (ISSUE.md 1.53).
  // 1. Insert a, update it, and compact: a's old version is gone. Put the
  //    link to it back in a's CURR version, as a compaction of the old
  //    versions alone leaves it, and sm1 before ISSUE.md 2.32 left it.
  // 2. Close the database, and open it again.
  // 3. Insert b, and update it in another session's open transaction: the
  //    old version has an id above the one that a names.
  // 4. Read a, which queues it, and run a row pass: it reaps a alone, and
  //    b reads as committed.
  // 5. Abort the update: b reads as committed, also after a GC run.
  chain_fixture_t f;
  const uint64_t c = mkchain(f.s);
  // 1.
  chain_put(f.s, c, "a", "v1", true);
  chain_put(f.s, c, "a", "v2", false);
  const uint64_t gone = curr_of(f.s, c, "a").prev;
  REQUIRE(gone != 0);
  REQUIRE(sm1::compact(f.s, c) == 0);
  std::vector<std::string> payloads;
  REQUIRE(old_entries(f.s, c, &payloads).empty());
  set_prev(f.s, c, "a", gone);
  // 2.
  REQUIRE(sm1::closedb(f.s) == 0);
  f.home.reattach();
  f.s = f.open();
  // 3.
  chain_put(f.s, c, "b", "w1", true);
  sm1::session_t *t = f.open();
  begin_xct(t);
  REQUIRE(sm1::chain_update(t, c, "b", "w2") == 0);
  CHECK(curr_of(f.s, c, "b").prev > gone);
  // 4.
  CHECK(read_one(f.s, c, "a") == "v2");
  CHECK(sm1::row_reap_pass(f.s) == 1);
  CHECK(curr_of(f.s, c, "a").prev == 0);
  CHECK(read_one(f.s, c, "b") == "w1");
  // 5.
  REQUIRE(sm1::abort(t) == 0);
  CHECK(read_one(f.s, c, "b") == "w1");
  gc_run_once(f.s->db);
  CHECK(read_one(f.s, c, "b") == "w1");
}

TEST_CASE("a chained seek to an excluded start key stays past it") {
  // Verify a seek to the start key of an open range gives no excluded row.
  // 1. Commit the keys a and b.
  // 2. Scan (a, ...], seek to a, inclusive, and expect b.
  chain_fixture_t f;
  uint64_t st = mkchain(f.s);
  begin_xct(f.s);
  REQUIRE(sm1::chain_insert(f.s, st, "a", "1") == 0);
  REQUIRE(sm1::chain_insert(f.s, st, "b", "2") == 0);
  commit_xct(f.s);
  begin_xct(f.s);
  sm1::scan_t *c = nullptr;
  REQUIRE(sm1::chain_scan(f.s, st, "a", 1, 0, nullptr, 0, 0, c) == 0);
  REQUIRE(sm1::scan_seek(c, "a", 1) == 0);
  std::string_view k, v;
  REQUIRE(sm1::scannxt(c, k, v) == 0);
  CHECK(k == "b");
  sm1::scanend(c);
  commit_xct(f.s);
}
