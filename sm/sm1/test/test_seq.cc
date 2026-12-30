/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_seq.cc -- named sequences: sm1::mkseq and sm1::rmseq are
 * transactional, while the values sm1::nextseq hands out are
 * persistent, strictly increasing, and not.
 */

#include "doctest.h"
#include "util.h"

#include "db.h"
#include "session.h"
#include "sm0_codec.h"
#include "sm0_defer.h"
#include "sm1.h"

#include <rocksdb/utilities/stackable_db.h>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

/* A database "db", opened with opt, reopenable. */
class seq_fixture_t {
public:
  /* Create "db" and open it with opt. */
  explicit seq_fixture_t(const sm1::options_t *opt = nullptr) : m_opt(opt) {
    REQUIRE(sm1::mkdb(m_home.env(), "db", nullptr) == 0);
    m_s = open();
  }

  /* The fixture's session. */
  sm1::session_t *s() const { return m_s; }

  /* The home directory. */
  home_t &home() { return m_home; }

  /* A new session on "db". */
  sm1::session_t *open() const {
    sm1::session_t *s = opendb(m_home.env(), "db", m_opt);
    REQUIRE_MESSAGE(s, sm1::errmsg());
    return s;
  }

  /* Close the session, reattach, and reopen "db". */
  void reopen() {
    REQUIRE(sm1::closedb(m_s) == 0);
    m_home.reattach();
    m_s = open();
  }

private:
  home_t m_home;
  const sm1::options_t *m_opt;
  sm1::session_t *m_s = nullptr;
};

/* The number of sequence leases in the database's CF:meta. */
int meta_seq_keys(sm1::session_t *s) {
  std::unique_ptr<rocksdb::Iterator> it(
      s->db->rdb->NewIterator(rocksdb::ReadOptions(), s->db->cf_meta));
  int n = 0;
  for (it->Seek(SM1_META_SEQ_PREFIX); it->Valid(); it->Next()) {
    if (!it->key().starts_with(SM1_META_SEQ_PREFIX)) {
      break;
    }
    n++;
  }
  return n;
}

/* The sequence every test uses unless it makes its own. */
const char *const SEQ = "s";

/* Create a sequence in its own committed transaction. */
void commit_mkseq(sm1::session_t *s, const char *name, uint64_t start,
                  uint64_t increment) {
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE_MESSAGE(sm1::mkseq(s, name, start, increment) == 0, sm1::errmsg());
  REQUIRE(sm1::commit(s) == 0);
}

/* The next value of name, failing the test on an error. */
uint64_t next(sm1::session_t *s, const char *name = SEQ) {
  uint64_t v = 0;
  REQUIRE_MESSAGE(sm1::nextseq(s, name, v) == 0, sm1::errmsg());
  return v;
}

} // namespace

/*
 * Child: hand out values forever, writing each to stdout after
 * sm1::nextseq returns it.
 */
int seq_child_main(const char *homedir) {
  sm1::env_t *env = attach(homedir);
  sm1::session_t *s = env ? opendb(env, "db", nullptr) : nullptr;
  if (!s) {
    return 2;
  }
  for (;;) {
    uint64_t v;
    if (sm1::nextseq(s, "s", v) != 0 || write(1, &v, sizeof(v)) != sizeof(v)) {
      return 3;
    }
  }
}

/*
 * Child: draw sequence "end" until it fails, then die with no close, as
 * a crash does: the leases are all that reaches the disk.
 */
int seq_end_child_main(const char *homedir) {
  sm1::env_t *env = attach(homedir);
  sm1::session_t *s = env ? opendb(env, "db", nullptr) : nullptr;
  if (!s) {
    return 2;
  }
  uint64_t v = 0;
  while (0 == sm1::nextseq(s, "end", v)) {
  }
  _exit(0 == write(1, &v, sizeof(v)) ? 3 : 0);
}

TEST_CASE("a sequence starts at its start and steps by its increment") {
  // Verify the basic contract, and that sequences are separate.
  // 1. The first value of a sequence is its start; each later
  //    value is one increment higher, with or without an active
  //    transaction.
  // 2. A second sequence keeps its own position.
  // 3. NULL arguments fail with SM_ERR_INVALID.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, SEQ, 1000, 1);
  commit_mkseq(s, "by7", 5, 7);
  uint64_t v = next(s);
  CHECK(v == 1000);
  for (int i = 0; i < 100; i++) {
    uint64_t w = next(s);
    CHECK(w == v + 1);
    v = w;
  }
  CHECK(next(s, "by7") == 5);
  CHECK(next(s, "by7") == 12);
  CHECK(next(s, "by7") == 19);
  CHECK(next(s) == v + 1);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::serializable) == 0);
  CHECK(next(s) == v + 2);
  REQUIRE(sm1::commit(s) == 0);
  uint64_t out;
  CHECK(sm1::nextseq(nullptr, SEQ, out) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm1::nextseq(s, std::string_view("s\0q", 3), out) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

TEST_CASE(
    "a sequence's lease renewal leaves the timestamp lease's mutex free") {
  // Verify a Sequence's synced lease write does not hold alloc_mu, which
  // a commit's timestamp lease renewal takes under commit_mu.
  // 1. Make a sequence; its first draw renews the lease.
  // 2. As the lease is written, a hook tries alloc_mu from another thread.
  // 3. The mutex is free.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, SEQ, 1, 1);
  bool held = true;
  s->db->test_before_seq_lease = [&] {
    std::thread([&] {
      held = !s->db->alloc_mu.try_lock();
      if (!held) {
        s->db->alloc_mu.unlock();
      }
    }).join();
    return rocksdb::Status::OK();
  };
  CHECK(next(s) == 1);
  s->db->test_before_seq_lease = nullptr;
  CHECK_FALSE(held);
}

TEST_CASE("a sequence refuses a malformed or unreadable lease") {
  // Verify a failed lease read never restarts a used sequence.
  // 1. Draw from a sequence and retain its persisted lease.
  // 2. Drop its memory state and inject corruption or a read error.
  // 3. Require nextseq and lastseq to fail without changing state.
  // 4. Restore the lease and require a value above the first draw.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, SEQ, 1, 1);
  REQUIRE(1 == next(s));
  sm1::seqref_t ref;
  REQUIRE(0 == sm1::seqref(s, SEQ, ref));
  std::string key(SM1_META_SEQ_PREFIX);
  sm0::put_be64(key, ref.seqid);
  std::string lease;
  REQUIRE(s->db->rdb->Get(rocksdb::ReadOptions(), s->db->cf_meta, key, &lease)
              .ok());
  // Stop background access before replacing the database for the probe.
  sm1_internal::gc_stop(s->db);
  s->db->seqs.erase(ref.seqid);
  rocksdb::DB *original = s->db->rdb;
  sm1::errnum_t expected = sm1::SM_ERR_CORRUPT;
  std::string stored = lease;

  defer { s->db->test_before_meta_read = nullptr; };
  SUBCASE("malformed lease") {
    stored = "bad";
    REQUIRE(original->Put(rocksdb::WriteOptions(), s->db->cf_meta, key, stored)
                .ok());
  }
  SUBCASE("malformed lease of 9 bytes") {
    // Only UINT64_MAX and a byte 1 is one of that size.
    stored = lease + '\1';
    REQUIRE(original->Put(rocksdb::WriteOptions(), s->db->cf_meta, key, stored)
                .ok());
  }
  SUBCASE("failed lease read") {
    // Fail only lease reads; catalog lookups still work.
    s->db->test_before_meta_read = [](rocksdb::Slice key) {
      return key.starts_with(SM1_META_SEQ_PREFIX)
                 ? rocksdb::Status::IOError("lease read failed")
                 : rocksdb::Status::OK();
    };
    expected = sm1::SM_ERR_IO;
  }
  uint64_t out = 77;
  CHECK(-1 == sm1::nextseq(s, SEQ, out));
  CHECK(expected == sm1::errnum());
  CHECK(77 == out);
  CHECK(-1 == sm1::lastseq(s, SEQ, out));
  CHECK(expected == sm1::errnum());
  CHECK(77 == out);
  CHECK(0 == s->db->seqs.count(ref.seqid));
  std::string after;
  REQUIRE(
      original->Get(rocksdb::ReadOptions(), s->db->cf_meta, key, &after).ok());
  CHECK(stored == after);
  s->db->test_before_meta_read = nullptr;
  REQUIRE(
      original->Put(rocksdb::WriteOptions(), s->db->cf_meta, key, lease).ok());
  CHECK(next(s) > 1);
}

TEST_CASE("a sequence drawn by its ref goes on as by its name") {
  // Verify sm1::seqref and sm1::nextseq by ref, a look-up once.
  // 1. A ref of a sequence by 7 from 5 draws 5, then by name 12,
  //    then by the ref 19: the one sequence.
  // 2. A ref of a temporary sequence draws its values, and fails
  //    with SM_ERR_NOTFOUND once the sequence is dropped.
  // 3. A ref of no sequence fails with SM_ERR_NOTFOUND.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, "by7", 5, 7);
  sm1::seqref_t ref;
  REQUIRE(sm1::seqref(s, "by7", ref) == 0);
  uint64_t v = 0;
  REQUIRE(sm1::nextseq(s, ref, v) == 0);
  CHECK(v == 5);
  CHECK(next(s, "by7") == 12);
  REQUIRE(sm1::nextseq(s, ref, v) == 0);
  CHECK(v == 19);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::mkseq(s, "tq", 1, 1, true) == 0);
  REQUIRE(sm1::commit(s) == 0);
  sm1::seqref_t tref;
  REQUIRE(sm1::seqref(s, "tq", tref) == 0);
  REQUIRE(sm1::nextseq(s, tref, v) == 0);
  CHECK(v == 1);
  REQUIRE(sm1::nextseq(s, tref, v) == 0);
  CHECK(v == 2);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm1::rmseq(s, "tq") == 0);
  REQUIRE(sm1::commit(s) == 0);
  CHECK(sm1::nextseq(s, tref, v) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);

  CHECK(sm1::seqref(s, "none", ref) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
}

TEST_CASE("sm1_mkseq and sm1_rmseq are transactional; the values are not") {
  // Verify the split: the definition follows the transaction,
  // the position does not.
  // 1. A sequence created but not committed is usable at once
  //    by its own transaction, and gone after an abort.
  // 2. Created and committed, it is usable by another session.
  // 3. Dropped and committed, sm1::nextseq fails with
  //    SM_ERR_NOTFOUND; created again under the same name, it
  //    starts over at its start.
  // 4. sm1::mkseq of a live name fails with SM_ERR_EXISTS,
  //    sm1::rmseq of an unknown one with SM_ERR_NOTFOUND, and
  //    increment 0 with SM_ERR_INVALID.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  sm1::session_t *o = f.open();
  uint64_t v = 0;
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::mkseq(s, SEQ, 100, 1) == 0);
  CHECK(next(s) == 100);
  CHECK(sm1::nextseq(o, SEQ, v) == -1); // not committed yet
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  REQUIRE(sm1::abort(s) == 0);
  CHECK(sm1::nextseq(s, SEQ, v) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);

  commit_mkseq(s, SEQ, 100, 1);
  CHECK(next(o) == 100);
  CHECK(next(s) == 101);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(sm1::mkseq(s, SEQ, 1, 1) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_EXISTS);
  CHECK(sm1::rmseq(s, "nope") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  CHECK(sm1::mkseq(s, "zero", 1, 0) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  REQUIRE(sm1::rmseq(s, SEQ) == 0);
  REQUIRE(sm1::commit(s) == 0);
  CHECK(sm1::nextseq(s, SEQ, v) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);

  commit_mkseq(s, SEQ, 100, 1);
  CHECK(next(s) == 100); // a new sequence, starting over
  sm1::closedb(o);
}

TEST_CASE("dropping a sequence deletes its lease from CF:meta") {
  // Verify the commit-time cleanup of a dropped sequence.
  // 1. Draw a value, which persists a lease keyed by seqid.
  // 2. Drop the sequence and commit: the lease is gone, so
  //    CF:meta keeps nothing for it.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, SEQ, 1000, 1);
  CHECK(next(s) == 1000);
  CHECK(meta_seq_keys(s) == 1);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::rmseq(s, SEQ) == 0);
  CHECK(meta_seq_keys(s) == 1); // not until it commits
  REQUIRE(sm1::commit(s) == 0);
  CHECK(meta_seq_keys(s) == 0);
}

TEST_CASE("a prepared drop of a sequence deletes its lease when it commits") {
  // Verify the commit-time cleanup of a dropped sequence when the
  // drop was prepared first.
  // 1. Draw a value, which persists a lease keyed by seqid.
  // 2. Drop the sequence and prepare: the lease stays.
  // 3. Commit by gid: the lease is gone.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, SEQ, 1000, 1);
  CHECK(next(s) == 1000);
  CHECK(meta_seq_keys(s) == 1);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::rmseq(s, SEQ) == 0);
  REQUIRE_MESSAGE(sm1::prepare(s, "g") == 0, sm1::errmsg());
  CHECK(meta_seq_keys(s) == 1);
  REQUIRE_MESSAGE(sm1::commit_prepared(s, "g") == 0, sm1::errmsg());
  CHECK(meta_seq_keys(s) == 0);
}

TEST_CASE("a prepared drop of a sequence deletes its lease after a restart") {
  // Verify the same when the process restarts between the prepare
  // and the commit.
  // 1. Draw a value, drop the sequence, and prepare.
  // 2. Restart, and commit by gid: the lease is gone.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, SEQ, 1000, 1);
  CHECK(next(s) == 1000);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::rmseq(s, SEQ) == 0);
  REQUIRE_MESSAGE(sm1::prepare(s, "g") == 0, sm1::errmsg());
  f.reopen();
  s = f.s();
  REQUIRE_MESSAGE(sm1::commit_prepared(s, "g") == 0, sm1::errmsg());
  CHECK(meta_seq_keys(s) == 0);
}

TEST_CASE("a sequence hands out its last value, then fails") {
  // Verify the end of the range, where a step would wrap.
  // 1. A sequence starting two steps below UINT64_MAX hands
  //    out both values.
  // 2. The next call fails with SM_ERR_INVALID, and keeps
  //    failing.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, "end", UINT64_MAX - 1, 1);
  CHECK(next(s, "end") == UINT64_MAX - 1);
  CHECK(next(s, "end") == UINT64_MAX);
  uint64_t v = 0;
  CHECK(sm1::nextseq(s, "end", v) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm1::nextseq(s, "end", v) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

TEST_CASE("an abort does not give a sequence value back") {
  // Verify the values are not transactional.
  // 1. Take a value inside a transaction, then abort it.
  // 2. The next value is still greater.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, SEQ, 1000, 1);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t v = next(s);
  REQUIRE(sm1::abort(s) == 0);
  CHECK(next(s) > v);
}

TEST_CASE("sequences of the same name in two databases are separate") {
  // Verify a sequence belongs to its database.
  // 1. Both databases have a sequence "s" starting at 1000.
  // 2. Taking values from one does not advance the other.
  seq_fixture_t f;
  REQUIRE(sm1::mkdb(f.home().env(), "db2", nullptr) == 0);
  sm1::session_t *t = opendb(f.home().env(), "db2", nullptr);
  REQUIRE(t);
  commit_mkseq(f.s(), SEQ, 1000, 1);
  commit_mkseq(t, SEQ, 1000, 1);
  CHECK(next(f.s()) == 1000);
  CHECK(next(f.s()) == 1001);
  CHECK(next(t) == 1000);
  sm1::closedb(t);
}

TEST_CASE("the sequence survives reopening, across many leases") {
  // Verify persistence, with a tiny lease so it renews often.
  // 1. With ts_lease = 3, take 20 values, then reopen, five
  //    times over.
  // 2. Every value is greater than every value before it.
  sm1::options_t opt;
  opt.ts_lease = 3;
  seq_fixture_t f(&opt);
  commit_mkseq(f.s(), SEQ, 1000, 1);
  uint64_t last = 0;
  for (int round = 0; round < 5; round++) {
    CAPTURE(round);
    for (int i = 0; i < 20; i++) {
      uint64_t v = next(f.s());
      CHECK(v > last);
      last = v;
    }
    f.reopen();
  }
}

TEST_CASE("concurrent sessions never receive the same value") {
  // Verify uniqueness under concurrency.
  // 1. Four threads, each on its own session, take 2000 values.
  // 2. Each thread's values increase, and all 8000 are distinct.
  seq_fixture_t f;
  commit_mkseq(f.s(), SEQ, 1000, 1);
  std::vector<sm1::session_t *> sessions;
  for (int t = 0; t < 4; t++) {
    sessions.push_back(f.open());
  }
  std::mutex mu;
  std::set<uint64_t> all;
  std::vector<std::thread> threads;
  int out_of_order = 0;
  for (sm1::session_t *s : sessions) {
    threads.emplace_back([&, s] {
      std::vector<uint64_t> mine;
      for (int i = 0; i < 2000; i++) {
        uint64_t v = 0;
        sm1::nextseq(s, SEQ, v);
        mine.push_back(v);
      }
      std::lock_guard<std::mutex> guard(mu);
      for (size_t i = 1; i < mine.size(); i++) {
        out_of_order += mine[i] <= mine[i - 1];
      }
      all.insert(mine.begin(), mine.end());
    });
  }
  for (std::thread &t : threads) {
    t.join();
  }
  CHECK(out_of_order == 0);
  CHECK(all.size() == 8000);
  for (sm1::session_t *s : sessions) {
    sm1::closedb(s);
  }
}

TEST_CASE("values handed out before a kill are never handed out again") {
  // Verify persistence against SIGKILL.
  // 1. A child process takes values as fast as it can and
  //    reports each; kill it after 10000.
  // 2. Reattach: the next value is greater than every value the
  //    child reported.
  seq_fixture_t f;
  commit_mkseq(f.s(), SEQ, 1000, 1);
  REQUIRE(sm1::closedb(f.s()) == 0);
  f.home().detach();
  int fds[2];
  REQUIRE(pipe(fds) == 0);
  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    // In the child: stdout becomes the pipe, then exec.
    dup2(fds[1], 1);
    close(fds[0]);
    close(fds[1]);
    execl("/proc/self/exe", "test_sm1", "--seq-child", f.home().path(),
          (char *)nullptr);
    _exit(127);
  }
  close(fds[1]);
  uint64_t v = 0, highest = 0;
  int got = 0;
  while (got < 10000 && read(fds[0], &v, sizeof(v)) == sizeof(v)) {
    highest = v;
    got++;
  }
  REQUIRE(got == 10000);
  kill(pid, SIGKILL);
  int status;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  while (read(fds[0], &v, sizeof(v)) == sizeof(v)) {
    highest = v;
  }
  close(fds[0]);

  f.home().attach();
  sm1::session_t *s = f.open();
  CHECK(next(s) > highest);
  sm1::closedb(s);
}

TEST_CASE("sm1_lastseq reports the last value without drawing one") {
  // Verify that sm1::lastseq reads the position and never moves it.
  // 1. An unknown sequence fails with SM_ERR_NOTFOUND, and one
  //    that never handed out a value returns 1.
  // 2. After values are drawn it reports the last one, with or
  //    without a transaction, and the next draw follows it.
  // 3. A value drawn in a transaction that aborts stays drawn.
  // 4. After a clean reopen it reports the last value exactly: the
  //    close kept the sequence's place, and the next draw is one
  //    increment above it.
  // 5. A reopen with no draw since leaves it where it was:
  //    sm1::lastseq persists no lease of its own.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  uint64_t out = 0;
  CHECK(sm1::lastseq(s, "nope", out) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  commit_mkseq(s, SEQ, 1, 1);
  CHECK(sm1::lastseq(s, SEQ, out) == 1);

  // 2. Draw three, then read it both ways.
  for (int i = 0; i < 3; i++) {
    next(s);
  }
  REQUIRE(sm1::lastseq(s, SEQ, out) == 0);
  CHECK(out == 3);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm1::lastseq(s, SEQ, out) == 0);
  CHECK(out == 3);
  CHECK(next(s) == 4);

  // 3. Abort the transaction that drew 4.
  REQUIRE(sm1::abort(s) == 0);
  REQUIRE(sm1::lastseq(s, SEQ, out) == 0);
  CHECK(out == 4);

  // 4. Reopen: nothing of the block is skipped.
  f.reopen();
  s = f.s();
  uint64_t bound = 0;
  REQUIRE(sm1::lastseq(s, SEQ, bound) == 0);
  CHECK(bound == 4);

  // 5. Reopen again without drawing, then draw.
  f.reopen();
  s = f.s();
  REQUIRE(sm1::lastseq(s, SEQ, out) == 0);
  CHECK(out == bound);
  CHECK(next(s) == bound + 1);
  REQUIRE(sm1::lastseq(s, SEQ, out) == 0);
  CHECK(out == bound + 1);
}

TEST_CASE("an exhausted sequence stays exhausted after a reopen") {
  // Verify a reopen does not hand out the last value twice: the state
  // is in memory, and the lease on disk says the last block began.
  // 1. Draw a sequence to its last value; the next call fails.
  // 2. Close the database and open it again.
  // 3. The next call must still fail.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, "end", UINT64_MAX - 1, 1);
  CHECK(next(s, "end") == UINT64_MAX - 1);
  CHECK(next(s, "end") == UINT64_MAX);
  uint64_t v = 0;
  CHECK(sm1::nextseq(s, "end", v) == -1);
  f.reopen();
  CHECK(-1 == sm1::nextseq(f.s(), "end", v));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
}

TEST_CASE("a sequence whose last value is below the largest stays exhausted") {
  // Verify the same with an increment above 1, whose last value is not
  // UINT64_MAX.
  // 1. A sequence by 7, from 10 below the largest, gives two values.
  // 2. The next call fails.
  // 3. After a reopen it fails still, and gives neither value again.
  seq_fixture_t f;
  sm1::session_t *s = f.s();
  commit_mkseq(s, "end", UINT64_MAX - 10, 7);
  CHECK(next(s, "end") == UINT64_MAX - 10);
  CHECK(next(s, "end") == UINT64_MAX - 3);
  uint64_t v = 0;
  CHECK(sm1::nextseq(s, "end", v) == -1);
  f.reopen();
  CHECK(-1 == sm1::nextseq(f.s(), "end", v));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
}

TEST_CASE("a clean close keeps a sequence's place at its last values") {
  // Verify that a reopen loses no value next to UINT64_MAX, and that
  // sm1::lastseq is exact there (issue 1.70).
  // 1. For each start and increment, whose values are few, make a sequence
  //    and reopen: sm1::lastseq says that none was handed out.
  // 2. Draw each value after a reopen: none is missing, and none comes twice.
  //    sm1::lastseq gives it, before and after the next reopen, and after one
  //    more with no draw between.
  // 3. The next draw fails, and sm1::lastseq still gives the last value.
  const uint64_t max = UINT64_MAX;
  struct {
    uint64_t start, increment;
    std::vector<uint64_t> values;
  } const cases[] = {
      {max, 1, {max}},
      {max - 1, 1, {max - 1, max}},
      {max - 14, 7, {max - 14, max - 7, max}},
      {max - 10, 7, {max - 10, max - 3}},
      {5, max - 6, {5, max - 1}},
  };
  for (const auto &c : cases) {
    CAPTURE(c.start);
    seq_fixture_t f;
    auto last = [&]() {
      uint64_t v = 0;
      int rc = sm1::lastseq(f.s(), SEQ, v);
      REQUIRE_MESSAGE(rc >= 0, sm1::errmsg());
      return rc == 1 ? std::string("none") : std::to_string(v);
    };
    // 1.
    commit_mkseq(f.s(), SEQ, c.start, c.increment);
    f.reopen();
    CHECK("none" == last());
    // 2.
    uint64_t v = 0;
    for (uint64_t want : c.values) {
      CAPTURE(want);
      v = 0;
      CHECK(0 == sm1::nextseq(f.s(), SEQ, v));
      CHECK(want == v);
      for (int i = 0; i < 3; i++) {
        CAPTURE(i);
        CHECK(std::to_string(want) == last());
        f.reopen();
      }
    }
    // 3.
    CHECK(-1 == sm1::nextseq(f.s(), SEQ, v));
    CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
    CHECK(std::to_string(c.values.back()) == last());
  }
}

TEST_CASE("a last value drawn after a clean close is not repeated") {
  // Verify that the place a clean close keeps ends at the next draw: a crash
  // after it does not give the last value again (issue 1.70).
  // 1. Draw the value before the last, and close.
  // 2. A child draws the last value, and dies with no close.
  // 3. Attach again: the next call fails, and sm1::lastseq gives the last.
  seq_fixture_t f;
  commit_mkseq(f.s(), "end", UINT64_MAX - 1, 1);
  CHECK(UINT64_MAX - 1 == next(f.s(), "end"));
  REQUIRE(sm1::closedb(f.s()) == 0);
  f.home().detach();
  std::string out, err;
  REQUIRE(0 == run_child("--seq-end-child", f.home().path(), out, err));
  uint64_t v = 0;
  REQUIRE(sizeof(v) == out.size());
  memcpy(&v, out.data(), sizeof(v));
  CHECK(UINT64_MAX == v);
  f.home().attach();
  sm1::session_t *s = f.open();
  CHECK(-1 == sm1::nextseq(s, "end", v));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  REQUIRE(0 == sm1::lastseq(s, "end", v));
  CHECK(UINT64_MAX == v);
  REQUIRE(sm1::closedb(s) == 0);
}

TEST_CASE("an exhausted sequence stays exhausted after a crash") {
  // Verify a crash, which keeps no position, repeats no last value.
  // 1. A child draws a sequence to its end, and dies with no close.
  // 2. Attach again: the next call fails.
  seq_fixture_t f;
  commit_mkseq(f.s(), "end", UINT64_MAX - 1, 1);
  REQUIRE(sm1::closedb(f.s()) == 0);
  f.home().detach();
  std::string out, err;
  REQUIRE(0 == run_child("--seq-end-child", f.home().path(), out, err));
  REQUIRE(sizeof(uint64_t) == out.size());
  f.home().attach();
  sm1::session_t *s = f.open();
  uint64_t v = 0;
  CHECK(-1 == sm1::nextseq(s, "end", v));
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  REQUIRE(sm1::closedb(s) == 0);
}
