/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_groupsync.cc -- a commit's WAL sync, made by sm1 outside
 * RocksDB's write queue, one commit syncing for all that wait
 * (../DBMGR.md, ../XCTMGR.md §8.2).
 */

#include "doctest.h"
#include "util.h"

#include "sm0_defer.h"

#include "db.h"
#include "env.h"
#include "session.h"
#include "sm1.h"

#include <signal.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include <rocksdb/env.h>
#include <rocksdb/file_system.h>

namespace {

/*
 * A file system that, at a power cut, loses what its files did not
 * sync. From cut() on, every write, sync, delete and rename fails, as
 * the machine is off, so a close cannot make anything durable; then
 * lose_unsynced() truncates every file it made to the size its last
 * sync before the cut saw.
 */
class powercut_fs_t : public rocksdb::FileSystemWrapper {
public:
  /* Over the default file system. */
  powercut_fs_t() : FileSystemWrapper(rocksdb::FileSystem::Default()) {}

  /* The name RocksDB's registry knows it by. */
  const char *Name() const override { return "powercut_fs_t"; }

  /* Make the file, and count its syncs; none after the cut. */
  rocksdb::IOStatus
  NewWritableFile(const std::string &fname, const rocksdb::FileOptions &opts,
                  std::unique_ptr<rocksdb::FSWritableFile> *result,
                  rocksdb::IODebugContext *dbg) override {
    if (m_cut) {
      return off();
    }
    rocksdb::IOStatus s = target()->NewWritableFile(fname, opts, result, dbg);
    if (s.ok()) {
      std::lock_guard<std::mutex> guard(m_mu);
      m_synced[fname] = 0;
      *result = std::make_unique<file_t>(std::move(*result), this, fname);
    }
    return s;
  }

  /* Delete the file; not after the cut. */
  rocksdb::IOStatus DeleteFile(const std::string &fname,
                               const rocksdb::IOOptions &o,
                               rocksdb::IODebugContext *dbg) override {
    return m_cut ? off() : target()->DeleteFile(fname, o, dbg);
  }

  /* Rename the file; not after the cut. */
  rocksdb::IOStatus RenameFile(const std::string &src, const std::string &dst,
                               const rocksdb::IOOptions &o,
                               rocksdb::IODebugContext *dbg) override {
    return m_cut ? off() : target()->RenameFile(src, dst, o, dbg);
  }

  /* The power goes. */
  void cut() { m_cut = true; }

  /* Truncate each file made to what it had synced before the cut. */
  void lose_unsynced() {
    std::lock_guard<std::mutex> guard(m_mu);
    for (const auto &kv : m_synced) {
      // A file deleted before the cut is gone anyway.
      if (::access(kv.first.c_str(), F_OK) == 0) {
        REQUIRE(::truncate(kv.first.c_str(), (off_t)kv.second) == 0);
      }
    }
  }

private:
  /* What every call fails with once the power is cut. */
  static rocksdb::IOStatus off() {
    return rocksdb::IOStatus::IOError("the power is cut");
  }

  /* A file whose syncs record its size; after the cut it writes nothing. */
  class file_t : public rocksdb::FSWritableFileOwnerWrapper {
  public:
    file_t(std::unique_ptr<rocksdb::FSWritableFile> &&t, powercut_fs_t *fs,
           std::string name)
        : FSWritableFileOwnerWrapper(std::move(t)), m_fs(fs),
          m_name(std::move(name)) {}

    /* Append; not after the cut. */
    rocksdb::IOStatus Append(const rocksdb::Slice &data,
                             const rocksdb::IOOptions &o,
                             rocksdb::IODebugContext *dbg) override {
      return m_fs->m_cut ? off() : target()->Append(data, o, dbg);
    }

    /* Append with a checksum; not after the cut. */
    rocksdb::IOStatus Append(const rocksdb::Slice &data,
                             const rocksdb::IOOptions &o,
                             const rocksdb::DataVerificationInfo &info,
                             rocksdb::IODebugContext *dbg) override {
      return m_fs->m_cut ? off() : target()->Append(data, o, info, dbg);
    }

    /* Flush to the OS; not after the cut. */
    rocksdb::IOStatus Flush(const rocksdb::IOOptions &o,
                            rocksdb::IODebugContext *dbg) override {
      return m_fs->m_cut ? off() : target()->Flush(o, dbg);
    }

    /* Sync, and record the size it made durable. */
    rocksdb::IOStatus Sync(const rocksdb::IOOptions &o,
                           rocksdb::IODebugContext *dbg) override {
      if (m_fs->m_cut) {
        return off();
      }
      rocksdb::IOStatus s = target()->Sync(o, dbg);
      record(s, dbg);
      return s;
    }

    /* Fsync, and record the size it made durable. */
    rocksdb::IOStatus Fsync(const rocksdb::IOOptions &o,
                            rocksdb::IODebugContext *dbg) override {
      if (m_fs->m_cut) {
        return off();
      }
      rocksdb::IOStatus s = target()->Fsync(o, dbg);
      record(s, dbg);
      return s;
    }

  private:
    /* Keep the file's size as synced. */
    void record(const rocksdb::IOStatus &s, rocksdb::IODebugContext *dbg) {
      if (s.ok()) {
        uint64_t size = target()->GetFileSize(rocksdb::IOOptions(), dbg);
        std::lock_guard<std::mutex> guard(m_fs->m_mu);
        m_fs->m_synced[m_name] = size;
      }
    }

    powercut_fs_t *m_fs;
    std::string m_name;
  };

  std::mutex m_mu;
  std::map<std::string, uint64_t> m_synced; /* file -> synced size */
  std::atomic<bool> m_cut{false};
};

/* A database "db" with store 1, opened with opt. */
class sync_fixture_t {
public:
  /* Create "db" and store 1; the first session opens "db" with opt. */
  explicit sync_fixture_t(const sm1::options_t *opt = nullptr) {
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

/*
 * How many commits wait in the commit queue, not yet in a leader's
 * batch, read under commit_mu.
 */
int sync_line_length(sm1_internal::db_t *db) {
  // Hold commit_mu to walk the queue the commits keep under it.
  std::lock_guard<std::mutex> guard(db->commit_mu);
  int n = 0;
  for (sm1_internal::commit_entry_t *e = db->commit_head; e; e = e->next) {
    n++;
  }
  return n;
}

/* Wait up to 10 seconds for n commits to wait in the commit queue. */
bool wait_for_waiters(sm1_internal::db_t *db, int n) {
  auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < until) {
    if (sync_line_length(db) == n) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

} // namespace

TEST_CASE("a commit survives a power cut once sm1::commit returns") {
  // Verify the commit's WAL sync makes what sm1::commit returned for
  // durable, its version with its record (../DBMGR.md §8.2).
  // 1. Make "db" on a file system that loses unsynced data at a
  //    power cut.
  // 2. Commit "a" in a new store.
  // 3. Cut the power, close the database, and lose what was not
  //    synced.
  // 4. Open "db" again: "a" is there.
  home_t home;
  auto fs = std::make_shared<powercut_fs_t>();
  // Every file of "db" through the power-cut file system.
  home.env()->wal_env = rocksdb::NewCompositeEnv(fs);
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);

  REQUIRE(commit_one(s, store, "a") == 0);

  fs->cut();
  REQUIRE(sm1::closedb(s) == 0);
  // Detach closes the database; lose its unsynced data before the
  // attach, whose recovery opens it again.
  home.detach();
  fs->lose_unsynced();
  home.attach();

  s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(s, store, "a") == "v");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("a commit survives a power cut under manual_wal_flush") {
  // Verify the commit's sync writes RocksDB's WAL buffer out before
  // it syncs: SyncWAL() alone syncs the file without the buffer.
  // 1. Make "db" on a file system that loses unsynced data at a
  //    power cut, opened with manual_wal_flush=true.
  // 2. Commit "a" in a new store.
  // 3. Cut the power, close the database, and lose what was not
  //    synced.
  // 4. Open "db" again: "a" is there.
  home_t home;
  auto fs = std::make_shared<powercut_fs_t>();
  // Every file of "db" through the power-cut file system.
  home.env()->wal_env = rocksdb::NewCompositeEnv(fs);
  sm1::options_t opt;
  opt.rocksdb_options = "manual_wal_flush=true";
  REQUIRE(sm1::mkdb(home.env(), "db", &opt) == 0);
  sm1::session_t *s = opendb(home.env(), "db", &opt);
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);

  REQUIRE(commit_one(s, store, "a") == 0);

  fs->cut();
  REQUIRE(sm1::closedb(s) == 0);
  // Detach closes the database; lose its unsynced data before the
  // attach, whose recovery opens it again.
  home.detach();
  fs->lose_unsynced();
  home.attach();

  s = opendb(home.env(), "db", &opt);
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(s, store, "a") == "v");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("a commit is visible only once the WAL is synced past it") {
  // Verify a commit publishes after its sync, not before: until then
  // its xid is in flight (../DBMGR.md §8.2).
  // 1. Session A commits "a"; its sync stalls.
  // 2. A's commit has not returned, and a new snapshot of B's does
  //    not see "a".
  // 3. Let the sync go: A's commit returns, and B's next snapshot
  //    sees "a".
  sync_fixture_t f;
  sm1::session_t *a = f.first();
  sm1::session_t *b = f.open();

  std::promise<void> entered, release;
  std::shared_future<void> released = release.get_future().share();
  std::atomic<int> calls{0};
  f.db()->test_before_sync = [&] {
    if (calls++ == 0) {
      entered.set_value();
      released.wait();
    }
    return rocksdb::Status::OK();
  };
  // Declared after the state the hook uses and before the guards,
  // as locals go in reverse: on every way out the guards let the
  // stalls go, then the futures wait for their commits, and only
  // then does the hook's state go.
  std::future<int> a_rc;
  // Let the stalled sync go on every way out of the test: a failed
  // REQUIRE would otherwise hang in the destructor of an
  // std::async future, which waits for its commit to return.
  sm0::scope_guard_t let_go([&] { release.set_value(); });

  a_rc = std::async(std::launch::async,
                    [&] { return commit_one(a, f.store(), "a"); });
  REQUIRE(entered.get_future().wait_for(std::chrono::seconds(10)) ==
          std::future_status::ready);
  // Time for A's commit to have returned, were it not to wait.
  CHECK(a_rc.wait_for(std::chrono::milliseconds(300)) !=
        std::future_status::ready);

  REQUIRE(sm1::begin(b, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(b, f.store(), "a") == "<none>");
  REQUIRE(sm1::commit(b) == 0);

  let_go.dismiss();
  release.set_value();
  CHECK(a_rc.get() == 0);
  f.db()->test_before_sync = nullptr;
  REQUIRE(sm1::begin(b, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(b, f.store(), "a") == "v");
  REQUIRE(sm1::commit(b) == 0);
  REQUIRE(sm1::closedb(b) == 0);
}

TEST_CASE("a commit that has a status is visible") {
  // Verify that no session finds a transaction committed before visible_ts
  // covers it. A writer that waits for it goes on by its status, and then
  // reads at visible_ts (dg issue 124, ../XCTMGR.md §8.2).
  // 1. In each round, A writes a key. A thread asks for the status of A's
  //    xid again and again, until it is committed, and then reads
  //    visible_ts.
  // 2. A commits.
  // 3. visible_ts was at A's commit_ts or past it, in every round.
  sync_fixture_t f;
  sm1::session_t *a = f.first();
  sm1_internal::db_t *db = f.db();
  int early = 0;
  for (int i = 0; i < 1000; i++) {
    // 1.
    REQUIRE(sm1::begin(a, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm1::insert(a, f.store(), "k" + std::to_string(i), "v") == 0);
    const uint64_t xid = a->xid;
    std::atomic<bool> asking{false};
    std::future<bool> covered = std::async(std::launch::async, [&] {
      uint64_t commit_ts = 0;
      while (sm1_internal::XCT_IN_FLIGHT ==
             sm1_internal::xct_status(db, xid, &commit_ts)) {
        asking = true;
      }
      return db->visible_ts.load() >= commit_ts;
    });
    while (!asking) {
      std::this_thread::yield();
    }
    // 2.
    int rc = sm1::commit(a);
    // 3.
    early += !covered.get();
    REQUIRE(rc == 0);
  }
  CHECK(early == 0);
}

/*
 * The failed-sync child: make a store and write its storeid to
 * stdout, then commit "a" with its WAL sync failing, which aborts
 * the process. Returns only on a setback.
 */
int sync_fail_child_main(const char *homedir) {
  sm1::env_t *env = attach(homedir);
  sm1::session_t *s = env ? opendb(env, "db") : nullptr;
  uint64_t store = 0;
  if (!s || sm1::begin(s, sm1::xctlevel_t::repeatable_read) != 0 ||
      sm1::mkstore(s, store) != 0 || sm1::commit(s) != 0) {
    return 2;
  }
  if (write(1, &store, sizeof(store)) != (ssize_t)sizeof(store)) {
    return 3;
  }
  s->db->test_before_sync = [] { return rocksdb::Status::IOError("injected"); };
  commit_one(s, store, "a");
  return 4;
}

TEST_CASE("a failed sync aborts the process") {
  // Verify a failed WAL sync ends the process, so no commit it was
  // to cover returns, and the reopen decides them from the WAL
  // (../XCTMGR.md §8.2).
  // 1. Make "db", and leave the home directory to a child.
  // 2. The child commits "a", and its sync fails: it dies of
  //    SIGABRT, having said *** FATAL *** on stderr.
  // 3. Attach again: "a" is committed, as its record reached the
  //    OS before the abort, though the sync failed.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  home.detach();
  std::string out, err;
  int status = run_child("--sync-fail-child", home.path(), out, err);
  CAPTURE(err);
  REQUIRE(WIFSIGNALED(status));
  CHECK(WTERMSIG(status) == SIGABRT);
  CHECK(err.find("*** FATAL *** database db: WAL sync failed") !=
        std::string::npos);
  uint64_t store = 0;
  REQUIRE(out.size() == sizeof(store));
  memcpy(&store, out.data(), sizeof(store));

  home.attach();
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(s, store, "a") == "v");
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("one sync serves the commits that wait while another runs") {
  // Verify the commits waiting behind a sync share the next one, as
  // PostgreSQL's XLogFlush() does (../XCTMGR.md §8.2).
  // 1. Session A commits "a"; its sync stalls.
  // 2. Fifteen sessions commit meanwhile: each joins the commit
  //    queue and waits for A's sync.
  // 3. Let A's sync go: the fifteen share a second batch and sync,
  //    the oldest of them leading it.
  sync_fixture_t f;
  sm1::session_t *a = f.first();
  std::vector<sm1::session_t *> others;
  for (int i = 0; i < 15; i++) {
    others.push_back(f.open());
  }

  std::promise<void> entered, release;
  std::shared_future<void> released = release.get_future().share();
  std::atomic<int> calls{0};
  f.db()->test_before_sync = [&] {
    if (calls++ == 0) {
      entered.set_value();
      released.wait();
    }
    return rocksdb::Status::OK();
  };
  // Declared after the state the hook uses and before the guards,
  // as locals go in reverse: on every way out the guards let the
  // stalls go, then the futures wait for their commits, and only
  // then does the hook's state go.
  std::future<int> a_rc;
  std::vector<std::future<int>> rcs;
  // Let the stalled sync go on every way out of the test: a failed
  // REQUIRE would otherwise hang in the destructor of an
  // std::async future, which waits for its commit to return.
  sm0::scope_guard_t let_go([&] { release.set_value(); });

  a_rc = std::async(std::launch::async,
                    [&] { return commit_one(a, f.store(), "a"); });
  REQUIRE(entered.get_future().wait_for(std::chrono::seconds(10)) ==
          std::future_status::ready);
  for (size_t i = 0; i < others.size(); i++) {
    rcs.push_back(std::async(std::launch::async, [&, i] {
      return commit_one(others[i], f.store(), "k" + std::to_string(i));
    }));
  }
  // Every one is in the queue once it waits for the sync.
  REQUIRE(wait_for_waiters(f.db(), (int)others.size()));

  let_go.dismiss();
  release.set_value();
  CHECK(a_rc.get() == 0);
  for (std::future<int> &rc : rcs) {
    CHECK(rc.get() == 0);
  }
  CHECK(calls == 2);
  f.db()->test_before_sync = nullptr;
  for (sm1::session_t *s : others) {
    REQUIRE(sm1::closedb(s) == 0);
  }
}

TEST_CASE("the next sync goes to the oldest commit waiting") {
  // Verify the leader that ends a sync hands the next batch to the
  // oldest commit in the queue, and returns no other before that
  // batch's sync (../XCTMGR.md §8.2).
  // 1. Session A commits "a"; its sync stalls.
  // 2. Five sessions commit in turn, each in the queue before the
  //    next starts.
  // 3. Let A's sync go; the second sync stalls.
  // 4. The first of the five leads it, its batch all five: the queue
  //    is empty, and none of the five has returned.
  // 5. Let it go: every commit returns, after two syncs in all.
  sync_fixture_t f;
  sm1::session_t *a = f.first();
  std::vector<sm1::session_t *> others;
  for (int i = 0; i < 5; i++) {
    others.push_back(f.open());
  }

  std::promise<void> entered1, entered2, release1, release2;
  std::shared_future<void> released1 = release1.get_future().share();
  std::shared_future<void> released2 = release2.get_future().share();
  std::atomic<int> calls{0};
  // Which of the five leads the second sync: its index, or -1.
  std::atomic<int> second_leader{-1};
  // Each commit's thread knows its index; A's is -1.
  static thread_local int t_index = -1;
  f.db()->test_before_sync = [&] {
    int n = calls++;
    if (n == 0) {
      entered1.set_value();
      released1.wait();
    } else if (n == 1) {
      second_leader = t_index;
      entered2.set_value();
      released2.wait();
    }
    return rocksdb::Status::OK();
  };
  // Declared after the state the hook uses and before the guards,
  // as locals go in reverse: on every way out the guards let the
  // stalls go, then the futures wait for their commits, and only
  // then does the hook's state go.
  std::future<int> a_rc;
  std::vector<std::future<int>> rcs;
  // Let each stalled sync go on every way out of the test: a failed
  // REQUIRE would otherwise hang in the destructor of an
  // std::async future, which waits for its commit to return.
  sm0::scope_guard_t let_go1([&] { release1.set_value(); });
  sm0::scope_guard_t let_go2([&] { release2.set_value(); });

  a_rc = std::async(std::launch::async,
                    [&] { return commit_one(a, f.store(), "a"); });
  REQUIRE(entered1.get_future().wait_for(std::chrono::seconds(10)) ==
          std::future_status::ready);
  for (size_t i = 0; i < others.size(); i++) {
    rcs.push_back(std::async(std::launch::async, [&, i] {
      t_index = (int)i;
      return commit_one(others[i], f.store(), "k" + std::to_string(i));
    }));
    // In the queue before the next one starts, so it is in order.
    REQUIRE(wait_for_waiters(f.db(), (int)i + 1));
  }

  let_go1.dismiss();
  release1.set_value();
  REQUIRE(entered2.get_future().wait_for(std::chrono::seconds(10)) ==
          std::future_status::ready);
  CHECK(a_rc.get() == 0);
  CHECK(second_leader == 0);
  CHECK(sync_line_length(f.db()) == 0);
  for (std::future<int> &rc : rcs) {
    CHECK(rc.wait_for(std::chrono::milliseconds(0)) !=
          std::future_status::ready);
  }

  let_go2.dismiss();
  release2.set_value();
  for (std::future<int> &rc : rcs) {
    CHECK(rc.get() == 0);
  }
  CHECK(calls == 2);
  f.db()->test_before_sync = nullptr;
  for (sm1::session_t *s : others) {
    REQUIRE(sm1::closedb(s) == 0);
  }
}

TEST_CASE("a commit without durability_sync does not sync") {
  // Verify durability_sync = 0 skips the commit's sync (../DBMGR.md §10).
  // 1. Open "db" with durability_sync = 0.
  // 2. Commit "a": no sync is made, and "a" is visible.
  sm1::options_t opt;
  opt.durability_sync = 0;
  sync_fixture_t f(&opt);
  sm1::session_t *a = f.first();
  std::atomic<int> calls{0};
  f.db()->test_before_sync = [&] {
    calls++;
    return rocksdb::Status::OK();
  };
  REQUIRE(commit_one(a, f.store(), "a") == 0);
  CHECK(calls == 0);
  f.db()->test_before_sync = nullptr;
  REQUIRE(sm1::begin(a, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(get(a, f.store(), "a") == "v");
  REQUIRE(sm1::commit(a) == 0);
}

namespace {

/* Pin key exclusive and write bytes to it, failing the test on an error. */
void put_page(sm1::session_t *s, uint64_t store, std::string_view key,
              std::string_view bytes) {
  sm1::page_t *pin = nullptr;
  std::string_view old;
  REQUIRE_MESSAGE(0 == sm1::pin_page(s, store, key, sm1::page_mode_t::ex,
                                     sm1::page_no_read, pin, old),
                  sm1::errmsg());
  int r = sm1::page_write(s, store, {{pin, key, bytes, false}});
  sm1::unpin_page(s, pin);
  REQUIRE_MESSAGE(0 == r, sm1::errmsg());
}

/* The page at key as s reads it, or "<none>"; fails on an error. */
std::string get_page(sm1::session_t *s, uint64_t store, std::string_view key) {
  sm1::page_t *pin = nullptr;
  std::string_view bytes;
  int r = sm1::pin_page(s, store, key, sm1::page_mode_t::sh, 0, pin, bytes);
  REQUIRE_MESSAGE(r >= 0, sm1::errmsg());
  if (1 == r) {
    return "<none>";
  }
  std::string out(bytes);
  sm1::unpin_page(s, pin);
  return out;
}

} // namespace

TEST_CASE("a page's write and drop are not synced; a commit's sync is") {
  // Verify sm1::page_write and sm1::page_drop do not sync the WAL, and
  // a later commit's sync makes them durable (../BTREEINDEX.md §6.3).
  // 1. Make "db" on a file system that loses unsynced data at a
  //    power cut.
  // 2. Write page "b", then commit row "x": the commit's sync covers
  //    "b".
  // 3. Drop the pages under "b", write page "a", and abort: no
  //    commit syncs after them.
  // 4. Cut the power, close the database, and lose what was not
  //    synced.
  // 5. Open "db" again: "x" and "b" are there, and "a" is not.
  home_t home;
  auto fs = std::make_shared<powercut_fs_t>();
  // Every file of "db" through the power-cut file system.
  home.env()->wal_env = rocksdb::NewCompositeEnv(fs);
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::session_t *s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t store = mkstore(s);
  REQUIRE(sm1::commit(s) == 0);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  put_page(s, store, "b", "bee");
  REQUIRE(sm1::insert(s, store, "x", "v") == 0);
  REQUIRE(sm1::commit(s) == 0);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE_MESSAGE(0 == sm1::page_drop(s, store, "b"), sm1::errmsg());
  put_page(s, store, "a", "ay");
  REQUIRE(sm1::abort(s) == 0);

  fs->cut();
  REQUIRE(sm1::closedb(s) == 0);
  // Detach closes the database; lose its unsynced data before the
  // attach, whose recovery opens it again.
  home.detach();
  fs->lose_unsynced();
  home.attach();

  s = opendb(home.env(), "db");
  REQUIRE(s);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK("v" == get(s, store, "x"));
  CHECK("bee" == get_page(s, store, "b"));
  CHECK("<none>" == get_page(s, store, "a"));
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("a power cut after a commit that drops keys loses the drop alone") {
  // Verify the crash that sm1::keys_drop allows: the commit it follows is
  // durable, the keys can be left, and a later commit's sync ends that.
  // Once with no later commit, and once with one:
  // 1. Make "db" on a file system that loses unsynced data at a power cut,
  //    and commit keys "i1" and "i2".
  // 2. Commit key "x", with a function that drops the keys under "i".
  // 3. The second time, commit key "y", whose sync covers the drop.
  // 4. Cut the power, lose what was not synced, and open "db" again: "x" is
  //    there. So are "i1" and "i2", whole, the first time, and neither the
  //    second.
  for (bool later : {false, true}) {
    CAPTURE(later);
    home_t home;
    auto fs = std::make_shared<powercut_fs_t>();
    // Every file of "db" through the power-cut file system.
    home.env()->wal_env = rocksdb::NewCompositeEnv(fs);
    REQUIRE(0 == sm1::mkdb(home.env(), "db", nullptr));
    sm1::session_t *s = opendb(home.env(), "db");
    REQUIRE(s);
    const auto begin = [&] {
      REQUIRE(0 == sm1::begin(s, sm1::xctlevel_t::read_committed));
    };
    begin();
    const uint64_t store = mkstore(s);
    REQUIRE(0 == sm1::insert(s, store, "i1", "one"));
    REQUIRE(0 == sm1::insert(s, store, "i2", "two"));
    REQUIRE(0 == sm1::commit(s));

    // 2.
    int rc = -2;
    begin();
    REQUIRE(0 == sm1::insert(s, store, "x", "v"));
    REQUIRE(0 ==
            sm1::on_commit(s, [&] { rc = sm1::keys_drop(s, store, "i"); }));
    REQUIRE(0 == sm1::commit(s));
    REQUIRE(0 == rc);

    // 3.
    if (later) {
      begin();
      REQUIRE(0 == sm1::insert(s, store, "y", "v"));
      REQUIRE(0 == sm1::commit(s));
    }

    // 4. Detach closes the database; lose its unsynced data before the
    // attach, whose recovery opens it again.
    fs->cut();
    REQUIRE(0 == sm1::closedb(s));
    home.detach();
    fs->lose_unsynced();
    home.attach();
    s = opendb(home.env(), "db");
    REQUIRE(s);
    begin();
    CHECK("v" == get(s, store, "x"));
    std::string_view v;
    if (later) {
      CHECK(1 == sm1::read(s, store, "i1", v));
      CHECK(1 == sm1::read(s, store, "i2", v));
    } else {
      CHECK("one" == get(s, store, "i1"));
      CHECK("two" == get(s, store, "i2"));
    }
    REQUIRE(0 == sm1::commit(s));
    REQUIRE(0 == sm1::closedb(s));
  }
}

namespace {

/* Whether mu can be had shared, by a thread that holds no part of it. */
bool free_to_read(std::shared_mutex &mu) {
  bool got = false;
  std::thread([&] {
    got = mu.try_lock_shared();
    if (got) {
      mu.unlock_shared();
    }
  }).join();
  return got;
}

/* Insert key in a transaction of s's, and commit it with publish. */
int commit_with(sm1::session_t *s, uint64_t store, const std::string &key,
                std::shared_mutex &mu, std::function<void()> publish) {
  if (sm1::begin(s, sm1::xctlevel_t::read_committed) != 0 ||
      sm1::insert(s, store, key, "v") != 0) {
    return -1;
  }
  return sm1::commit(s, mu, std::move(publish));
}

} // namespace

TEST_CASE("a commit publishes once visible, and not under its sync") {
  // Verify what sm1::commit with a publish function holds, and when.
  // 1. Session A locks an oid, inserts "a", and commits with a publish.
  // 2. At the WAL sync, the publish's mutex is free, and the publish has
  //    not run.
  // 3. In the publish, the mutex is held, another session sees "a", and
  //    the oid's lock is still A's.
  // 4. After the commit, the mutex and the lock are free.
  sync_fixture_t f;
  sm1::session_t *a = f.first();
  sm1::session_t *b = f.open();
  std::shared_mutex mu;
  const uint64_t oid = 5000;
  int runs = 0, runs_at_sync = -1, locked = -1;
  bool free_at_sync = false, free_in_publish = true;
  std::string seen;
  f.db()->test_before_sync = [&] {
    free_at_sync = free_to_read(mu);
    runs_at_sync = runs;
    return rocksdb::Status::OK();
  };
  REQUIRE(sm1::begin(a, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::lock_oid(a, oid, sm1::SM_LOCKMODE_EX) == 0);
  REQUIRE(sm1::insert(a, f.store(), "a", "v") == 0);
  CHECK(sm1::commit(a, mu, [&] {
          runs++;
          free_in_publish = free_to_read(mu);
          // Another session's look, on a thread of its own.
          std::thread([&] {
            sm1::begin(b, sm1::xctlevel_t::read_committed);
            seen = get(b, f.store(), "a");
            locked = sm1::trylock_oid(b, oid, sm1::SM_LOCKMODE_SH);
            sm1::abort(b);
          }).join();
        }) == 0);
  f.db()->test_before_sync = nullptr;
  CHECK(runs == 1);
  CHECK(free_at_sync);
  CHECK(runs_at_sync == 0);
  CHECK_FALSE(free_in_publish);
  CHECK(seen == "v");
  CHECK(locked == 1);
  CHECK(free_to_read(mu));
  REQUIRE(sm1::begin(b, sm1::xctlevel_t::read_committed) == 0);
  CHECK(sm1::trylock_oid(b, oid, sm1::SM_LOCKMODE_SH) == 0);
  REQUIRE(sm1::commit(b) == 0);
  REQUIRE(sm1::closedb(b) == 0);
}

TEST_CASE("a commit that publishes is not visible before it has the mutex") {
  // Verify no session finds a commit that is not in memory yet, with the
  // memory free to read: the leader takes the mutex first.
  // 1. Hold the publish's mutex shared, as a reader does.
  // 2. A commits "a" with a publish. 50 ms after its sync, a new snapshot
  //    of B's does not see "a", and the publish has not run.
  // 3. Let the mutex go: the commit ends, and B sees "a".
  sync_fixture_t f;
  sm1::session_t *a = f.first();
  sm1::session_t *b = f.open();
  std::shared_mutex mu;
  std::atomic<int> syncs{0}, runs{0};
  f.db()->test_before_sync = [&] {
    syncs++;
    return rocksdb::Status::OK();
  };
  std::future<int> rc;
  {
    std::shared_lock<std::shared_mutex> reading(mu);
    rc = std::async(std::launch::async, [&] {
      return commit_with(a, f.store(), "a", mu, [&] { runs++; });
    });
    for (int i = 0; i < 10000 && syncs == 0; i++) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(syncs == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(sm1::begin(b, sm1::xctlevel_t::read_committed) == 0);
    CHECK(get(b, f.store(), "a") == "<none>");
    CHECK(sm1::commit(b) == 0);
    CHECK(runs == 0);
  }
  CHECK(rc.get() == 0);
  f.db()->test_before_sync = nullptr;
  CHECK(runs == 1);
  REQUIRE(sm1::begin(b, sm1::xctlevel_t::read_committed) == 0);
  CHECK(get(b, f.store(), "a") == "v");
  REQUIRE(sm1::commit(b) == 0);
  REQUIRE(sm1::closedb(b) == 0);
}

TEST_CASE("a batch's commits publish in order, before who reads the memory") {
  // Verify the leader publishes for its batch, in commit order, and that who
  // finds one of its transactions committed finds both published.
  // 1. X's commit stalls in its sync. A's and B's commits, each with a
  //    publish, queue behind it, in that order: the next batch.
  // 2. C's insert of A's key waits for A's transaction.
  // 3. Let X go: C fails with SM_ERR_DUPKEY, and takes the mutex shared.
  //    The publishes ran before that, in order, in one hold of the mutex.
  sync_fixture_t f;
  sm1::session_t *x = f.first();
  sm1::session_t *a = f.open(), *b = f.open(), *c = f.open();
  std::shared_mutex mu;
  std::promise<void> entered, release;
  std::shared_future<void> released = release.get_future().share();
  std::atomic<int> calls{0};
  f.db()->test_before_sync = [&] {
    if (calls++ == 0) {
      entered.set_value();
      released.wait();
    }
    return rocksdb::Status::OK();
  };
  std::mutex order_mu;
  std::string order; /* who published, and who read */
  auto note = [&](char who) {
    std::lock_guard<std::mutex> guard(order_mu);
    order.push_back(who);
  };
  bool held_between = false;
  int c_rc = 0, c_err = 0;
  // Each in the order its thread is to be let go: see the test above.
  std::future<int> x_rc, a_rc, b_rc;
  std::future<void> c_done;
  sm0::scope_guard_t let_go([&] { release.set_value(); });

  x_rc = std::async(std::launch::async,
                    [&] { return commit_one(x, f.store(), "x"); });
  REQUIRE(entered.get_future().wait_for(std::chrono::seconds(10)) ==
          std::future_status::ready);
  a_rc = std::async(std::launch::async, [&] {
    return commit_with(a, f.store(), "a", mu, [&] {
      // Time for C to read and for B to publish, were they not to wait.
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      note('A');
      held_between = !free_to_read(mu);
    });
  });
  REQUIRE(wait_for_waiters(f.db(), 1));
  b_rc = std::async(std::launch::async, [&] {
    return commit_with(b, f.store(), "b", mu, [&] { note('B'); });
  });
  REQUIRE(wait_for_waiters(f.db(), 2));
  c_done = std::async(std::launch::async, [&] {
    sm1::begin(c, sm1::xctlevel_t::read_committed);
    c_rc = sm1::insert(c, f.store(), "a", "v");
    c_err = sm1::errnum();
    std::shared_lock<std::shared_mutex> reading(mu);
    note('C');
    sm1::abort(c);
  });
  CHECK(c_done.wait_for(std::chrono::milliseconds(50)) !=
        std::future_status::ready);

  let_go.dismiss();
  release.set_value();
  CHECK(x_rc.get() == 0);
  CHECK(a_rc.get() == 0);
  CHECK(b_rc.get() == 0);
  c_done.get();
  f.db()->test_before_sync = nullptr;
  CHECK(order == "ABC");
  CHECK(held_between);
  CHECK(calls == 2);
  CHECK(c_rc == -1);
  CHECK(c_err == sm1::SM_ERR_DUPKEY);
  for (sm1::session_t *s : {a, b, c}) {
    REQUIRE(sm1::closedb(s) == 0);
  }
}

TEST_CASE("a commit that fails publishes nothing") {
  // Verify the publish runs if and only if the transaction commits.
  // 1. With no transaction, and on a prepared session: the call fails.
  // 2. Write skew under SERIALIZABLE: one commit fails, and the publishes
  //    that ran are those of the commits that did not.
  // 3. A transaction that wrote nothing publishes at its commit.
  sync_fixture_t f;
  sm1::session_t *a = f.first();
  sm1::session_t *b = f.open();
  std::shared_mutex mu;
  int runs = 0;
  auto publish = [&] { runs++; };
  CHECK(sm1::commit(a, mu, publish) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTRANS);
  REQUIRE(sm1::begin(a, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::insert(a, f.store(), "p", "v") == 0);
  REQUIRE(sm1::prepare(a, "g") == 0);
  CHECK(sm1::commit(a, mu, publish) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_PREPARED);
  REQUIRE(sm1::commit(a) == 0);
  CHECK(runs == 0);

  for (sm1::session_t *s : {a, b}) {
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::serializable) == 0);
    CHECK(get(s, f.store(), "1") == "<none>");
    CHECK(get(s, f.store(), "2") == "<none>");
  }
  int ok = 0;
  ok += sm1::insert(a, f.store(), "1", "v") == 0 &&
        sm1::commit(a, mu, publish) == 0;
  ok += sm1::insert(b, f.store(), "2", "v") == 0 &&
        sm1::commit(b, mu, publish) == 0;
  CHECK(ok == 1);
  CHECK(runs == 1);
  CHECK(free_to_read(mu));

  sm1::abort(b);
  REQUIRE(sm1::begin(a, sm1::xctlevel_t::read_committed) == 0);
  CHECK(sm1::commit(a, mu, publish) == 0);
  CHECK(runs == 2);
  CHECK(free_to_read(mu));
  REQUIRE(sm1::closedb(b) == 0);
}
