/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_xct.cc -- the commit sequencer, the active-transaction
 * table and commit cache, and the abort on a failed commit record
 * (../DBMGR.md §6.6, ../XCTMGR.md §3.2, §8.2).
 */

#include "doctest.h"
#include "util.h"

#include "db.h"
#include "session.h"
#include "sm1.h"

#include <signal.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <vector>

namespace {

/* A database "db" with store 1, opened with opt. */
class xct_fixture_t {
public:
  /* Create "db" and store 1; the first session opens "db" with opt. */
  explicit xct_fixture_t(const sm1::options_t *opt = nullptr) {
    REQUIRE(sm1::mkdb(m_home.env(), "db", nullptr) == 0);
    m_first = opendb(m_home.env(), "db", opt);
    REQUIRE(m_first);
    REQUIRE(sm1::begin(m_first, sm1::xctlevel_t::repeatable_read) == 0);
    m_store = mkstore(m_first);
    REQUIRE(sm1::commit(m_first) == 0);
  }

  /* The store's storeid. */
  uint64_t store() const { return m_store; }

  /* The session the fixture opened. */
  sm1::session_t *first() const { return m_first; }

  /* Another session on "db". */
  sm1::session_t *open() const {
    sm1::session_t *s = opendb(m_home.env(), "db", nullptr);
    REQUIRE(s);
    return s;
  }

  /* The shared database object behind the sessions. */
  sm1_internal::db_t *db() const { return m_first->db; }

  /* The home directory. */
  home_t &home() { return m_home; }

private:
  home_t m_home;
  sm1::session_t *m_first = nullptr;
  uint64_t m_store = 0;
};

/* Insert key -> "v" into store in one committed transaction. */
int commit_one(sm1::session_t *s, uint64_t store, const std::string &key) {
  if (sm1::begin(s, sm1::xctlevel_t::repeatable_read) != 0 ||
      sm1::insert(s, store, key, "v") != 0) {
    return -1;
  }
  return sm1::commit(s);
}

} // namespace

TEST_CASE("committed_ts is the commit_ts of the thread's last commit") {
  // Verify sm1::committed_ts and sm1::visible_ts.
  // 1. A commit that wrote: committed_ts is above the visible_ts before
  //    it, and visible_ts has reached it.
  // 2. An on_commit function sees its transaction's committed_ts, though
  //    a newer function committed another transaction: that one's is
  //    higher. The caller sees its own after the call returns.
  // 3. A commit that wrote nothing: 0.
  xct_fixture_t f;
  sm1::session_t *s = f.first();
  sm1::session_t *other = f.open();
  // 1. The write.
  const uint64_t before = sm1::visible_ts(s);
  REQUIRE(commit_one(s, f.store(), "k1") == 0);
  const uint64_t ts1 = sm1::committed_ts();
  CHECK(ts1 > before);
  CHECK(sm1::visible_ts(s) >= ts1);
  // 2. The functions: the newer one runs first, and commits on another
  //    session.
  uint64_t seen = 0, inner = 0;
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::insert(s, f.store(), "k2", "v") == 0);
  REQUIRE(sm1::on_commit(s, [&] { seen = sm1::committed_ts(); }) == 0);
  REQUIRE(sm1::on_commit(s, [&] {
            REQUIRE(commit_one(other, f.store(), "k3") == 0);
            inner = sm1::committed_ts();
          }) == 0);
  REQUIRE(sm1::commit(s) == 0);
  const uint64_t ts2 = sm1::committed_ts();
  CHECK(ts2 > ts1);
  CHECK(seen == ts2);
  CHECK(inner > ts2);
  // 3. The read-only commit.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read, true) == 0);
  REQUIRE(sm1::commit(s) == 0);
  CHECK(sm1::committed_ts() == 0);
}

TEST_CASE("stmt_snapshot is the snapshot the statement's reads see") {
  // Verify sm1::stmt_snapshot at each level.
  // 1. Read committed, a statement begun: the snapshot is the
  //    visible_ts of the call. After another session commits, it stays,
  //    and a read does not see that commit.
  // 2. Read committed, no statement: the snapshot moves with each commit,
  //    as each read takes its own.
  // 3. Repeatable read: the snapshot sm1::begin took stays.
  // 4. Outside a transaction: SM_ERR_NOTRANS.
  xct_fixture_t f;
  sm1::session_t *s = f.first();
  sm1::session_t *other = f.open();
  std::string_view d;
  // 1. A statement.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::stmt_begin(s) == 0);
  uint64_t ts = 0, again = 0;
  REQUIRE(sm1::stmt_snapshot(s, ts) == 0);
  CHECK(ts == sm1::visible_ts(s));
  REQUIRE(commit_one(other, f.store(), "k1") == 0);
  REQUIRE(sm1::stmt_snapshot(s, again) == 0);
  CHECK(again == ts);
  CHECK(sm1::committed_ts() > ts);
  CHECK(sm1::read(s, f.store(), "k1", d) == 1);
  REQUIRE(sm1::commit(s) == 0);
  // 2. No statement.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::stmt_snapshot(s, ts) == 0);
  REQUIRE(commit_one(other, f.store(), "k2") == 0);
  REQUIRE(sm1::stmt_snapshot(s, again) == 0);
  CHECK(again >= sm1::committed_ts());
  CHECK(again > ts);
  REQUIRE(sm1::commit(s) == 0);
  // 3. Repeatable read.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::stmt_snapshot(s, ts) == 0);
  REQUIRE(commit_one(other, f.store(), "k3") == 0);
  REQUIRE(sm1::stmt_snapshot(s, again) == 0);
  CHECK(again == ts);
  CHECK(sm1::read(s, f.store(), "k3", d) == 1);
  REQUIRE(sm1::commit(s) == 0);
  // 4. No transaction.
  CHECK(sm1::stmt_snapshot(s, ts) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTRANS);
  sm1::closedb(other);
}

TEST_CASE("on_commit functions run after the commit, newest first, once") {
  // Verify when sm1::on_commit's functions run, and when they do not.
  // 1. A then B are added and the transaction commits: B ran before
  //    A, each outside any transaction, since each could begin one.
  // 2. The next commit runs nothing: a function runs once.
  // 3. A transaction that aborts runs none.
  // 4. A function added after a savepoint is dropped by a rollback
  //    to it; the one added before still runs.
  // 5. Outside a transaction it is SM_ERR_NOTRANS, and an empty
  //    function SM_ERR_INVALID.
  // 6. A prepared transaction keeps its functions: one runs when
  //    the session that prepared commits, another when a second
  //    session commits by gid, and neither before.
  xct_fixture_t f;
  sm1::session_t *s = f.first();
  std::string ran;
  auto add = [&](char c) {
    return sm1::on_commit(s, [&ran, s, c] {
      ran += c;
      if (sm1::begin(s, sm1::xctlevel_t::read_committed) == 0 &&
          sm1::abort(s) == 0) {
        ran += '.';
      }
    });
  };
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(add('A') == 0);
  REQUIRE(add('B') == 0);
  CHECK(ran.empty());
  REQUIRE(sm1::commit(s) == 0);
  CHECK(ran == "B.A.");

  REQUIRE(commit_one(s, f.store(), "k1") == 0);
  CHECK(ran == "B.A.");

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(add('C') == 0);
  REQUIRE(sm1::abort(s) == 0);
  REQUIRE(commit_one(s, f.store(), "k2") == 0);
  CHECK(ran == "B.A.");

  ran.clear();
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(add('D') == 0);
  REQUIRE(sm1::savepoint(s) == 1);
  REQUIRE(add('E') == 0);
  REQUIRE(sm1::rollback(s, 1) == 0);
  REQUIRE(sm1::commit(s) == 0);
  CHECK(ran == "D.");

  CHECK(add('F') == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTRANS);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(sm1::on_commit(s, nullptr) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  REQUIRE(sm1::abort(s) == 0);

  ran.clear();
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(add('G') == 0);
  REQUIRE(sm1::prepare(s, "own") == 0);
  CHECK(ran.empty());
  REQUIRE(sm1::commit(s) == 0);
  CHECK(ran == "G.");
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(add('H') == 0);
  REQUIRE(sm1::prepare(s, "other") == 0);
  sm1::session_t *t = f.open();
  REQUIRE(sm1::commit_prepared(t, "other") == 0);
  CHECK(ran == "G.H.");
  REQUIRE(sm1::closedb(t) == 0);
}

TEST_CASE("a stalled commit holds back every later commit's visibility") {
  // Verify the sequencer publishes in commit_ts order (../XCTMGR.md §3.2), and
  // a later commit returns only once it is visible (../XCTMGR.md).
  // 1. Session A commits "a" but stalls after claiming its
  //    commit_ts, before its status record is written.
  // 2. Session B commits "b" meanwhile: its commit does not return
  //    while A's is unpublished.
  // 3. A new snapshot sees neither "a" nor "b": B's later
  //    commit_ts must stay hidden while A's is unpublished.
  // 4. Release A: both commits return, and B's next transaction
  //    sees "b", as does a new snapshot both.
  xct_fixture_t f;
  sm1::session_t *a = f.first();
  sm1::session_t *b = f.open();
  sm1::session_t *c = f.open();

  std::promise<void> entered, release;
  std::shared_future<void> released = release.get_future().share();
  std::atomic<int> calls{0};
  f.db()->test_before_commit = [&](uint64_t) {
    if (calls++ == 0) {
      entered.set_value();
      released.wait();
    }
    return rocksdb::Status::OK();
  };

  std::thread ta([&] { CHECK(commit_one(a, f.store(), "a") == 0); });
  entered.get_future().wait();
  std::atomic<bool> b_done{false};
  std::string b_sees;
  // B's commit, then B's own next read of what it committed.
  std::thread tb([&] {
    CHECK(commit_one(b, f.store(), "b") == 0);
    b_done = true;
    CHECK(sm1::begin(b, sm1::xctlevel_t::repeatable_read) == 0);
    b_sees = get(b, f.store(), "b");
    CHECK(sm1::commit(b) == 0);
  });
  // Time for B's commit to have returned, were it not to wait.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(!b_done);

  REQUIRE(sm1::begin(c, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(c, f.store(), "a") == "<none>");
  CHECK(get(c, f.store(), "b") == "<none>");
  REQUIRE(sm1::commit(c) == 0);

  release.set_value();
  ta.join();
  tb.join();
  f.db()->test_before_commit = nullptr;
  CHECK(b_sees == "v");

  REQUIRE(sm1::begin(c, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(c, f.store(), "a") == "v");
  CHECK(get(c, f.store(), "b") == "v");
  REQUIRE(sm1::commit(c) == 0);
  sm1::closedb(b);
  sm1::closedb(c);
}

TEST_CASE("a batch's records go in commit_ts order, after the older batch") {
  // Verify the commits queued behind a stalled leader wait for it,
  // and are then written in one batch in commit_ts order and seen
  // together (../XCTMGR.md §8.2).
  // 1. A commits, and its record's write stalls in its leader.
  // 2. B, C and D commit meanwhile: each waits in the commit queue.
  // 3. None of the four has returned, and a new snapshot sees none.
  // 4. Release A: every commit returns, and a new snapshot sees all
  //    four rows.
  // 5. The records went in commit_ts order: A's, then B's, C's and
  //    D's in one batch.
  xct_fixture_t f;
  sm1::session_t *a = f.first();
  std::vector<sm1::session_t *> others = {f.open(), f.open(), f.open()};
  sm1::session_t *r = f.open();

  std::promise<void> a_in, a_go;
  std::shared_future<void> a_went = a_go.get_future().share();
  std::mutex mu;
  std::vector<uint64_t> written;
  f.db()->test_before_commit = [&](uint64_t commit_ts) {
    bool first;
    {
      std::lock_guard<std::mutex> guard(mu);
      first = written.empty();
      written.push_back(commit_ts);
    }
    if (first) {
      a_in.set_value();
      a_went.wait();
    }
    return rocksdb::Status::OK();
  };
  // Until n commits wait in the commit queue.
  auto queued = [&](int n) {
    for (;;) {
      {
        std::lock_guard<std::mutex> guard(f.db()->commit_mu);
        int k = 0;
        for (sm1_internal::commit_entry_t *e = f.db()->commit_head; e;
             e = e->next) {
          k++;
        }
        if (k == n) {
          return;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  std::atomic<int> done{0};
  std::thread ta([&] {
    CHECK(commit_one(a, f.store(), "a") == 0);
    done++;
  });
  a_in.get_future().wait();
  std::vector<std::thread> ts;
  const char *keys[] = {"b", "c", "d"};
  for (int i = 0; i < 3; i++) {
    ts.emplace_back([&, i] {
      CHECK(commit_one(others[i], f.store(), keys[i]) == 0);
      done++;
    });
    // In the queue before the next one starts, so it is in order.
    queued(i + 1);
  }
  // Time for the others to have returned, were they not to wait.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(0 == done);
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  for (const char *key : {"a", "b", "c", "d"}) {
    CHECK(get(r, f.store(), key) == "<none>");
  }
  REQUIRE(sm1::commit(r) == 0);

  a_go.set_value();
  ta.join();
  for (std::thread &t : ts) {
    t.join();
  }
  f.db()->test_before_commit = nullptr;
  CHECK(4 == done);
  REQUIRE(sm1::begin(r, sm1::xctlevel_t::repeatable_read) == 0);
  for (const char *key : {"a", "b", "c", "d"}) {
    CHECK(get(r, f.store(), key) == "v");
  }
  REQUIRE(sm1::commit(r) == 0);
  REQUIRE(4u == written.size());
  CHECK(std::is_sorted(written.begin(), written.end()));
  for (sm1::session_t *s : others) {
    sm1::closedb(s);
  }
  sm1::closedb(r);
}

/*
 * The failed-commit child: commit "old" in a new store and write
 * the storeid to stdout, then commit "x" with its status write
 * failing, which aborts the process. Returns only on a setback.
 */
int commit_fail_child_main(const char *homedir) {
  sm1::env_t *env = attach(homedir);
  sm1::session_t *s = env ? opendb(env, "db") : nullptr;
  uint64_t store = 0;
  if (!s || sm1::begin(s, sm1::xctlevel_t::repeatable_read) != 0 ||
      sm1::mkstore(s, store) != 0 || sm1::insert(s, store, "old", "v") != 0 ||
      sm1::commit(s) != 0) {
    return 2;
  }
  if (write(1, &store, sizeof(store)) != (ssize_t)sizeof(store)) {
    return 3;
  }
  if (sm1::begin(s, sm1::xctlevel_t::repeatable_read) != 0 ||
      sm1::insert(s, store, "x", "v") != 0) {
    return 4;
  }
  s->db->test_before_commit = [](uint64_t) {
    return rocksdb::Status::IOError("injected");
  };
  sm1::commit(s);
  return 5;
}

TEST_CASE("a failed status write aborts the process") {
  // Verify a commit whose record write fails ends the process, and
  // the reopen decides it from the WAL (../XCTMGR.md §8.2).
  // 1. Make "db", and leave the home directory to a child.
  // 2. The child commits "old", then fails the status write of
  //    "x": it dies of SIGABRT, having said *** FATAL *** on
  //    stderr.
  // 3. Attach again: "old" is committed, "x" never was, and
  //    writes work.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  home.detach();
  std::string out, err;
  int status = run_child("--commit-fail-child", home.path(), out, err);
  CAPTURE(err);
  REQUIRE(WIFSIGNALED(status));
  CHECK(WTERMSIG(status) == SIGABRT);
  CHECK(err.find("*** FATAL *** database db: commit record write failed") !=
        std::string::npos);
  uint64_t store = 0;
  REQUIRE(out.size() == sizeof(store));
  memcpy(&store, out.data(), sizeof(store));

  home.attach();
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(s, store, "old") == "v");
  CHECK(get(s, store, "x") == "<none>");
  put(s, store, "y", "v");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("the smallest commit cache gives the same answers") {
  // Verify eviction never changes visibility (../DBMGR.md §6.6, §17.2).
  // 1. Open "db" with commit_cache_entries = 1: one set of two
  //    slots, the smallest there is.
  // 2. Session A takes an RR snapshot.
  // 3. Session B commits 50 keys, one per transaction.
  // 4. A still sees none of them; a new snapshot sees all 50,
  //    by point read and by scan; the cache never holds more
  //    than its two slots.
  sm1::options_t opt;
  opt.commit_cache_entries = 1;
  xct_fixture_t f(&opt);
  sm1::session_t *a = f.first();
  sm1::session_t *b = f.open();

  REQUIRE(sm1::begin(a, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < 50; i++) {
    REQUIRE(commit_one(b, f.store(), "k" + std::to_string(100 + i)) == 0);
    CHECK(sm1_internal::xct_cache_used(f.db()) <= 2);
  }
  CHECK(get(a, f.store(), "k100") == "<none>");
  CHECK(get(a, f.store(), "k149") == "<none>");
  REQUIRE(sm1::commit(a) == 0);

  REQUIRE(sm1::begin(a, sm1::xctlevel_t::repeatable_read) == 0);
  for (int i = 0; i < 50; i++) {
    CHECK(get(a, f.store(), "k" + std::to_string(100 + i)) == "v");
  }
  sm1::scan_t *c = scan(a, f.store(), nullptr, 0, 0, nullptr, 0, 0);
  REQUIRE(c);
  int n = 0;
  std::string_view k, d;
  while (sm1::scannxt(c, k, d) == 0) {
    n++;
  }
  sm1::scanend(c);
  CHECK(n == 50);
  REQUIRE(sm1::commit(a) == 0);
  sm1::closedb(b);

  opt.commit_cache_entries = 0;
  REQUIRE(sm1::mkdb(f.home().env(), "db2", nullptr) == 0);
  CHECK(opendb(f.home().env(), "db2", &opt) == nullptr);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

TEST_CASE("a commit read from the status table is remembered") {
  // Verify a cache miss that finds a commit record keeps it, so
  // the next version of that transaction costs no disk read.
  // 1. Commit a key, noting the writer's xid, and close the
  //    database, which frees the cache: its idle time is 0, so its
  //    last session's close closes it.
  // 2. Reopen: the cache does not hold the xid.
  // 3. Read the key: it is there, and the xid is now cached.
  // 4. Read it again: the same answer, the same entry.
  home_t home;
  sm1::options_t now;
  now.idle_close_ms = 0;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db", &now);
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  put(s, store, "k", "v");
  const uint64_t xid = s->xid;
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);

  s = opendb(home.env(), "db", &now);
  REQUIRE(s);
  CHECK_FALSE(sm1_internal::xct_cache_has(s->db, xid));

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(s, store, "k") == "v");
  CHECK(sm1_internal::xct_cache_has(s->db, xid));

  CHECK(get(s, store, "k") == "v");
  CHECK(sm1_internal::xct_cache_has(s->db, xid));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

/* Commit key -> "v" from s in a transaction of its own; its xid. */
uint64_t commit_key(sm1::session_t *s, uint64_t store, const std::string &key) {
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  put(s, store, key, "v");
  uint64_t xid = s->xid;
  REQUIRE(sm1::commit(s) == 0);
  return xid;
}

TEST_CASE("a commit cache set holds two, and a third evicts the smaller xid") {
  // Verify the two-slot set (../XCTMGR.md §9.3).
  // 1. Open "db" with commit_cache_entries = 2: one set of two
  //    slots, which every transaction shares.
  // 2. Commit k1, then k2: both are cached.
  // 3. Commit k3: it takes the slot of k1, the smaller xid, and
  //    k2 stays.
  sm1::options_t opt;
  opt.commit_cache_entries = 2;
  xct_fixture_t f(&opt);
  sm1::session_t *b = f.open();
  const uint64_t x1 = commit_key(b, f.store(), "k1");
  const uint64_t x2 = commit_key(b, f.store(), "k2");
  CHECK(sm1_internal::xct_cache_has(f.db(), x1));
  CHECK(sm1_internal::xct_cache_has(f.db(), x2));

  const uint64_t x3 = commit_key(b, f.store(), "k3");
  CHECK_FALSE(sm1_internal::xct_cache_has(f.db(), x1));
  CHECK(sm1_internal::xct_cache_has(f.db(), x2));
  CHECK(sm1_internal::xct_cache_has(f.db(), x3));
  CHECK(sm1_internal::xct_cache_used(f.db()) == 2);
  sm1::closedb(b);
}

TEST_CASE("an old commit read back from disk keeps the newer of its set") {
  // Verify a miss takes the slot of the smaller xid, so a lookup of
  // an old transaction does not push out the newest commit.
  // 1. With one set of two, commit k1, k2 and k3: k2 and k3 are
  //    cached.
  // 2. Read k1: its commit is read from disk and cached in k2's
  //    slot, the smaller xid of the two; k3 stays.
  // 3. Read k2: it takes k1's slot in turn; k3 still stays.
  // 4. Every read is right.
  sm1::options_t opt;
  opt.commit_cache_entries = 2;
  xct_fixture_t f(&opt);
  sm1::session_t *a = f.first();
  sm1::session_t *b = f.open();
  const uint64_t x1 = commit_key(b, f.store(), "k1");
  const uint64_t x2 = commit_key(b, f.store(), "k2");
  const uint64_t x3 = commit_key(b, f.store(), "k3");
  REQUIRE(sm1_internal::xct_cache_has(f.db(), x3));

  REQUIRE(sm1::begin(a, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(a, f.store(), "k1") == "v");
  CHECK(sm1_internal::xct_cache_has(f.db(), x1));
  CHECK_FALSE(sm1_internal::xct_cache_has(f.db(), x2));
  CHECK(sm1_internal::xct_cache_has(f.db(), x3));

  CHECK(get(a, f.store(), "k2") == "v");
  CHECK(sm1_internal::xct_cache_has(f.db(), x2));
  CHECK_FALSE(sm1_internal::xct_cache_has(f.db(), x1));
  CHECK(sm1_internal::xct_cache_has(f.db(), x3));
  CHECK(get(a, f.store(), "k3") == "v");
  REQUIRE(sm1::commit(a) == 0);
  sm1::closedb(b);
}

TEST_CASE("a long transaction committing late is cached, and evicted first") {
  // Verify a commit always enters the cache, and the victim is the
  // smaller xid, not the earlier entry.
  // 1. With one set of two, L writes first, so its xid is the
  //    smallest, and does not commit yet.
  // 2. k2 commits, then L commits: both are cached, though L's
  //    xid is the smaller.
  // 3. k3 commits: it evicts L, the smaller xid, though L entered
  //    the cache after k2.
  // 4. An aborted writer is never cached.
  sm1::options_t opt;
  opt.commit_cache_entries = 2;
  xct_fixture_t f(&opt);
  sm1::session_t *l = f.open();
  sm1::session_t *b = f.open();
  REQUIRE(sm1::begin(l, sm1::xctlevel_t::read_committed) == 0);
  put(l, f.store(), "kl", "v");
  const uint64_t xl = l->xid;

  const uint64_t x2 = commit_key(b, f.store(), "k2");
  REQUIRE(xl < x2);
  REQUIRE(sm1::commit(l) == 0);
  CHECK(sm1_internal::xct_cache_has(f.db(), xl));
  CHECK(sm1_internal::xct_cache_has(f.db(), x2));

  const uint64_t x3 = commit_key(b, f.store(), "k3");
  CHECK_FALSE(sm1_internal::xct_cache_has(f.db(), xl));
  CHECK(sm1_internal::xct_cache_has(f.db(), x2));
  CHECK(sm1_internal::xct_cache_has(f.db(), x3));

  REQUIRE(sm1::begin(b, sm1::xctlevel_t::repeatable_read) == 0);
  put(b, f.store(), "k4", "v");
  const uint64_t x4 = b->xid;
  REQUIRE(sm1::abort(b) == 0);
  sm1::session_t *a = f.first();
  REQUIRE(sm1::begin(a, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(a, f.store(), "k4") == "<none>");
  CHECK_FALSE(sm1_internal::xct_cache_has(f.db(), x4));
  REQUIRE(sm1::commit(a) == 0);
  sm1::closedb(l);
  sm1::closedb(b);
}

TEST_CASE("concurrent commits become visible atomically and monotonically") {
  // Verify snapshot correctness under concurrent committers.
  // 1. Four writer threads each commit 200 transactions, each
  //    inserting a pair of keys "<t>.<i>.a" and "<t>.<i>.b".
  // 2. A reader thread repeatedly scans at a fresh RR snapshot
  //    and checks every pair is whole (both keys or neither)
  //    and the row count never shrinks.
  // 3. At the end every pair is visible.
  xct_fixture_t f;
  const int writers = 4, per_writer = 200;
  std::vector<sm1::session_t *> sessions;
  for (int t = 0; t < writers + 1; t++) {
    sessions.push_back(f.open());
  }
  std::atomic<bool> done{false};
  std::atomic<int> failures{0};

  std::vector<std::thread> threads;
  for (int t = 0; t < writers; t++) {
    threads.emplace_back([&, t] {
      sm1::session_t *s = sessions[t];
      for (int i = 0; i < per_writer; i++) {
        std::string base = std::to_string(t) + "." + std::to_string(i);
        if (sm1::begin(s, sm1::xctlevel_t::repeatable_read) != 0 ||
            sm1::insert(s, f.store(),
                        std::string_view((base + ".a").data(), base.size() + 2),
                        "v") != 0 ||
            sm1::insert(s, f.store(),
                        std::string_view((base + ".b").data(), base.size() + 2),
                        "v") != 0 ||
            sm1::commit(s) != 0) {
          failures++;
        }
      }
    });
  }

  size_t last = 0;
  int torn = 0, shrank = 0, scans = 0;
  std::thread reader([&] {
    sm1::session_t *s = sessions[writers];
    bool final_pass = false;
    while (!final_pass) {
      final_pass = done;
      if (sm1::begin(s, sm1::xctlevel_t::repeatable_read) != 0) {
        failures++;
        return;
      }
      sm1::scan_t *c = scan(s, f.store(), nullptr, 0, 0, nullptr, 0, 0);
      std::vector<std::string> keys;
      std::string_view k, d;
      while (c && sm1::scannxt(c, k, d) == 0) {
        keys.emplace_back(k);
      }
      sm1::scanend(c);
      sm1::commit(s);
      // Keys sort as "<t>.<i>.a" then "<t>.<i>.b": pairs are adjacent.
      if (keys.size() % 2 != 0) {
        torn++;
      }
      for (size_t j = 0; j + 1 < keys.size(); j += 2) {
        std::string ka = keys[j], kb = keys[j + 1];
        if (ka.back() != 'a' || kb.back() != 'b' ||
            ka.substr(0, ka.size() - 1) != kb.substr(0, kb.size() - 1)) {
          torn++;
        }
      }
      if (keys.size() < last) {
        shrank++;
      }
      last = keys.size();
      scans++;
    }
  });

  for (std::thread &t : threads) {
    t.join();
  }
  done = true;
  reader.join();
  CHECK(failures == 0);
  CHECK(torn == 0);
  CHECK(shrank == 0);
  CHECK(last == size_t(2 * writers * per_writer));
  MESSAGE("reader scans: " << scans);
  for (sm1::session_t *s : sessions) {
    sm1::closedb(s);
  }
}
