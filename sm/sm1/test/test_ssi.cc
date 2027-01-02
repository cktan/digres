/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_ssi.cc -- SSI's abort rule with the refinements of Ports
 * and Grittner (../XCTMGR.md §7.4): a dangerous structure
 * T1 -> T2 -> T3 fails a transaction only if T3 committed first,
 * and, where T1 is read-only, only if T3 committed before T1's
 * snapshot; and a transaction declared read-only at sm1::begin,
 * which may not write and drops its tracking once its snapshot
 * is safe (../XCTMGR.md §7.5).
 */

#include "doctest.h"
#include "util.h"

#include "db.h"
#include "session.h"
#include "sm1.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {

/* The isolation level every transaction here runs at. */
constexpr sm1::xctlevel_t SER = sm1::xctlevel_t::serializable;

/* A database with one store holding x = 0 and y = 0, and three sessions. */
class ssi_fixture_t {
public:
  /* Create "db", the store and its rows; open a, b and c. */
  ssi_fixture_t() {
    REQUIRE(sm1::mkdb(m_home.env(), "db", nullptr) == 0);
    a = opendb(m_home.env(), "db", nullptr);
    b = opendb(m_home.env(), "db", nullptr);
    c = opendb(m_home.env(), "db", nullptr);
    REQUIRE((a && b && c));
    REQUIRE(sm1::begin(a, sm1::xctlevel_t::repeatable_read) == 0);
    store = mkstore(a);
    put(a, store, "x", "0");
    put(a, store, "y", "0");
    REQUIRE(sm1::commit(a) == 0);
  }

  /* Close the sessions. */
  ~ssi_fixture_t() {
    sm1::closedb(a);
    sm1::closedb(b);
    sm1::closedb(c);
  }

  /* The row's value as s reads it now. */
  std::string read(sm1::session_t *s, const std::string &k) {
    return get(s, store, k);
  }

  /* s writes v into row k, which must succeed. */
  void write(sm1::session_t *s, const std::string &k, const std::string &v) {
    REQUIRE_MESSAGE(sm1::update(s, store, k, v) == 0, sm1::errmsg());
  }

  sm1::session_t *a = nullptr, *b = nullptr, *c = nullptr;
  uint64_t store = 0;

private:
  home_t m_home;
};

/* The SSI tracker's size in entries, points and ranges. */
size_t entries(sm1_internal::db_t *db) {
  std::lock_guard<std::mutex> guard(db->ssi_mu);
  size_t n = 0;
  for (const auto *node : db->ssi_nodes) {
    n += node->points.size() + node->ranges.size();
  }
  // The count that the limit goes by is this one.
  CHECK(n == db->ssi_entries);
  return n;
}

/* The SSI nodes of db. */
size_t nodes_of(sm1_internal::db_t *db) {
  std::lock_guard<std::mutex> guard(db->ssi_mu);
  return db->ssi_nodes.size();
}

/* Set db's limit, as the option ssi_max_entries does at its open. */
void set_limit(sm1_internal::db_t *db, size_t max) {
  std::lock_guard<std::mutex> guard(db->ssi_mu);
  db->ssi_max = max;
  db->ssi_trip = max;
}

/* Commit s, returning 0 or the error number. */
int finish(sm1::session_t *s) {
  return sm1::commit(s) == 0 ? 0 : sm1::errnum();
}

/* Whether s's transaction still holds SIREAD entries or edges. */
bool tracked(sm1::session_t *s) {
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  sm1_internal::ssi_node_t *n = s->ssi;
  return n &&
         (!n->points.empty() || !n->ranges.empty() || !n->out_edges.empty());
}

} // namespace

TEST_CASE("a write skew fails only the second to commit") {
  // Verify the commit-order rule on the shortest cycle, T1 -> T2 -> T1.
  // 1. A and B each read x and y; A writes x, B writes y.
  // 2. A commits: the cycle is not yet closed by a commit, so A
  //    succeeds, where the two-flag rule failed it.
  // 3. B commits: A, the other end, committed first, so B fails.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  REQUIRE(sm1::begin(f.b, SER) == 0);
  f.read(f.a, "x");
  f.read(f.a, "y");
  f.read(f.b, "x");
  f.read(f.b, "y");
  f.write(f.a, "x", "a");
  f.write(f.b, "y", "b");
  CHECK(finish(f.a) == 0);
  CHECK(finish(f.b) == sm1::SM_ERR_SERIALIZATION);
}

TEST_CASE("a chain whose last link commits last fails no one") {
  // Verify a structure T1 -> T2 -> T3 is safe unless T3 commits first.
  // 1. A reads x and B writes it: A -> B. B reads y and C writes
  //    it: B -> C. B is a pivot.
  // 2. A, then B, then C commit: T3, C, commits last, so all
  //    three succeed, where the two-flag rule failed B. A, B, C is
  //    a serial order that explains what each read.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  REQUIRE(sm1::begin(f.b, SER) == 0);
  REQUIRE(sm1::begin(f.c, SER) == 0);
  f.read(f.a, "x");
  f.read(f.b, "y");
  f.write(f.b, "x", "b");
  f.write(f.c, "y", "c");
  CHECK(finish(f.a) == 0);
  CHECK(finish(f.b) == 0);
  CHECK(finish(f.c) == 0);
}

TEST_CASE("a chain whose last link commits first fails the pivot") {
  // Verify the rule still fails the pivot when T3 commits first.
  // 1. A -> B -> C as above.
  // 2. C commits first, then B: T3 committed before T2 and T1 is
  //    still running, so B fails.
  // 3. A commits.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  REQUIRE(sm1::begin(f.b, SER) == 0);
  REQUIRE(sm1::begin(f.c, SER) == 0);
  f.read(f.a, "x");
  f.read(f.b, "y");
  f.write(f.b, "x", "b");
  f.write(f.c, "y", "c");
  CHECK(finish(f.c) == 0);
  CHECK(finish(f.b) == sm1::SM_ERR_SERIALIZATION);
  CHECK(finish(f.a) == 0);
}

TEST_CASE("a read-only T1 whose snapshot precedes T3's commit makes no "
          "anomaly") {
  // Verify the read-only rule (Ports and Grittner ../XCTMGR.md §2).
  // 1. A reads x, and B writes it: A -> B. B reads y, and C writes
  //    it: B -> C.
  // 2. C commits, then A commits having written nothing.
  // 3. B commits: T3 committed first, but after A's snapshot, and
  //    A is read-only, so A, B, C is still a serial order and B
  //    succeeds.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  REQUIRE(sm1::begin(f.b, SER) == 0);
  REQUIRE(sm1::begin(f.c, SER) == 0);
  f.read(f.a, "x");
  f.read(f.b, "y");
  f.write(f.b, "x", "b");
  f.write(f.c, "y", "c");
  CHECK(finish(f.c) == 0);
  CHECK(finish(f.a) == 0);
  CHECK(finish(f.b) == 0);
}

TEST_CASE("a read-only T1 that saw T3's commit is still an anomaly") {
  // Verify the read-only rule does not excuse Fekete's anomaly.
  // 1. B reads y; C writes y and commits: B -> C, C committed.
  // 2. A begins after C's commit, reads y (C's value) and x (not
  //    B's write): A -> B.
  // 3. A commits having written nothing.
  // 4. B writes x and commits: T3 committed before A's snapshot,
  //    so A saw C but not B, while B must precede C: B fails.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.b, SER) == 0);
  f.read(f.b, "y");
  REQUIRE(sm1::begin(f.c, SER) == 0);
  f.write(f.c, "y", "c");
  CHECK(finish(f.c) == 0);
  REQUIRE(sm1::begin(f.a, SER) == 0);
  CHECK(f.read(f.a, "y") == "c");
  CHECK(f.read(f.a, "x") == "0");
  f.write(f.b, "x", "b");
  CHECK(finish(f.a) == 0);
  CHECK(finish(f.b) == sm1::SM_ERR_SERIALIZATION);
}

TEST_CASE("an edge onto a committed pivot dooms the reader only if T3 "
          "committed first") {
  // Verify the rule where the pivot has already committed.
  // 1. A begins. B reads y and writes x, and commits; C then
  //    writes y and commits: B -> C, with C committing after B.
  // 2. A reads x, stepping past B's version: A -> B. B, the
  //    pivot, committed before C, so A is not doomed, where the
  //    two-flag rule doomed it.
  // 3. The same with C committing before B: A is doomed and fails
  //    at its commit.
  for (bool c_first : {false, true}) {
    CAPTURE(c_first);
    ssi_fixture_t f;
    REQUIRE(sm1::begin(f.a, SER) == 0);
    f.read(f.a, "z");
    REQUIRE(sm1::begin(f.b, SER) == 0);
    REQUIRE(sm1::begin(f.c, SER) == 0);
    f.read(f.b, "y");
    f.write(f.b, "x", "b");
    if (c_first) {
      f.write(f.c, "y", "c");
      CHECK(finish(f.c) == 0);
      CHECK(finish(f.b) == 0);
    } else {
      CHECK(finish(f.b) == 0);
      f.write(f.c, "y", "c");
      CHECK(finish(f.c) == 0);
    }
    CHECK(f.read(f.a, "x") == "0");
    CHECK(finish(f.a) == (c_first ? sm1::SM_ERR_SERIALIZATION : 0));
  }
}

TEST_CASE("a declared read-only transaction refuses to write") {
  // Verify sm1 enforces the declaration, at every level.
  // 1. Begin A declared read-only.
  // 2. An insert, an update, a delete and a mkstore each fail with
  //    SM_ERR_READONLY, and the transaction stays usable.
  // 3. A reads x and commits.
  for (sm1::xctlevel_t level : {sm1::xctlevel_t::read_committed,
                                sm1::xctlevel_t::repeatable_read, SER}) {
    CAPTURE((int)level);
    ssi_fixture_t f;
    REQUIRE(sm1::begin(f.a, level, true) == 0);
    CHECK(sm1::insert(f.a, f.store, "z", "a") != 0);
    CHECK(sm1::errnum() == sm1::SM_ERR_READONLY);
    CHECK(sm1::update(f.a, f.store, "x", "a") != 0);
    CHECK(sm1::errnum() == sm1::SM_ERR_READONLY);
    CHECK(sm1::erase(f.a, f.store, "x") != 0);
    CHECK(sm1::errnum() == sm1::SM_ERR_READONLY);
    uint64_t id = 0;
    CHECK(sm1::mkstore(f.a, id) != 0);
    CHECK(sm1::errnum() == sm1::SM_ERR_READONLY);
    CHECK(f.read(f.a, "x") == "0");
    CHECK(finish(f.a) == 0);
  }
}

TEST_CASE("a declared read-only T1 is read-only from its begin") {
  // Verify the read-only rule applies before T1 commits when it
  // is declared, and only at its commit when it is not.
  // 1. A, B and C begin, C read-only if declared.
  // 2. A reads x; B writes x and commits: A -> B, B committed.
  // 3. C reads y; A writes y: C -> A, A the pivot.
  // 4. A commits. B committed after C's snapshot, so if C is
  //    declared, C, A, B is a serial order and A commits; if not,
  //    C may yet write and A fails.
  // 5. C commits.
  for (bool declared : {false, true}) {
    CAPTURE(declared);
    ssi_fixture_t f;
    REQUIRE(sm1::begin(f.a, SER) == 0);
    REQUIRE(sm1::begin(f.b, SER) == 0);
    REQUIRE(sm1::begin(f.c, SER, declared) == 0);
    f.read(f.a, "x");
    f.write(f.b, "x", "b");
    CHECK(finish(f.b) == 0);
    CHECK(f.read(f.c, "y") == "0");
    f.write(f.a, "y", "a");
    CHECK(finish(f.a) == (declared ? 0 : sm1::SM_ERR_SERIALIZATION));
    CHECK(finish(f.c) == 0);
  }
}

TEST_CASE("an edge onto a committed pivot spares a declared read-only "
          "reader") {
  // Verify a declared read-only T1 is not doomed by T3 committing
  // after its snapshot.
  // 1. C begins, read-only if declared; A and B begin.
  // 2. A reads x; B writes x and commits: A -> B.
  // 3. A writes y and commits: it has no edge in, so it commits.
  // 4. C reads y, stepping past A's version: C -> A, onto a
  //    committed pivot whose T3, B, committed after C's snapshot.
  // 5. C commits if declared; if not, it was doomed at step 4.
  for (bool declared : {false, true}) {
    CAPTURE(declared);
    ssi_fixture_t f;
    REQUIRE(sm1::begin(f.c, SER, declared) == 0);
    REQUIRE(sm1::begin(f.a, SER) == 0);
    REQUIRE(sm1::begin(f.b, SER) == 0);
    f.read(f.a, "x");
    f.write(f.b, "x", "b");
    CHECK(finish(f.b) == 0);
    f.write(f.a, "y", "a");
    CHECK(finish(f.a) == 0);
    CHECK(f.read(f.c, "y") == "0");
    CHECK(finish(f.c) == (declared ? 0 : sm1::SM_ERR_SERIALIZATION));
  }
}

TEST_CASE("a read-only snapshot with no writer alongside is safe at once") {
  // Verify the safe-snapshot release when nothing is concurrent.
  // 1. C begins declared read-only with no other transaction.
  // 2. C reads x and scans the store: it leaves no SIREAD entry.
  // 3. A writes x and commits; C commits.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.c, SER, true) == 0);
  CHECK(f.read(f.c, "x") == "0");
  sm1::scan_t *cur = scan(f.c, f.store, nullptr, 0, 0, nullptr, 0, 0);
  REQUIRE(cur);
  sm1::scanend(cur);
  CHECK_FALSE(tracked(f.c));
  REQUIRE(sm1::begin(f.a, SER) == 0);
  f.write(f.a, "x", "a");
  CHECK(finish(f.a) == 0);
  CHECK(finish(f.c) == 0);
}

TEST_CASE("a read-only snapshot becomes safe when its writers finish") {
  // Verify the release once every concurrent writer has ended
  // without an edge out to a transaction committed before it.
  // 1. A and B begin; C begins declared read-only.
  // 2. C reads x and opens a cursor over the store, reading one
  //    row: it is tracked.
  // 3. A writes y and commits: C waits on B still.
  // 4. B aborts: C's snapshot is safe and its entries go.
  // 5. C's cursor reads on and closes; C commits.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  REQUIRE(sm1::begin(f.b, SER) == 0);
  REQUIRE(sm1::begin(f.c, SER, true) == 0);
  CHECK(f.read(f.c, "x") == "0");
  sm1::scan_t *cur = scan(f.c, f.store, nullptr, 0, 0, nullptr, 0, 0);
  REQUIRE(cur);
  std::string_view k, v;
  REQUIRE(sm1::scannxt(cur, k, v) == 0);
  CHECK(tracked(f.c));
  f.write(f.a, "y", "a");
  CHECK(finish(f.a) == 0);
  CHECK(tracked(f.c));
  REQUIRE(sm1::abort(f.b) == 0);
  CHECK_FALSE(tracked(f.c));
  while (sm1::scannxt(cur, k, v) == 0) {
  }
  sm1::scanend(cur);
  CHECK(f.read(f.c, "y") == "0");
  CHECK_FALSE(tracked(f.c));
  CHECK(finish(f.c) == 0);
}

TEST_CASE("an unsafe read-only snapshot stays tracked and still fails") {
  // Verify Fekete's read-only anomaly with T1 declared read-only.
  // 1. A reads x; B writes x and commits: A -> B.
  // 2. C begins declared read-only, after B's commit, while A runs.
  // 3. C reads x, and sees B's value.
  // 4. A writes y and commits, with an edge out to B, which
  //    committed before C's snapshot: C's snapshot is unsafe and
  //    C stays tracked.
  // 5. C reads y, stepping past A's version: C -> A, B before C's
  //    snapshot, so C is doomed and fails at its commit.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  REQUIRE(sm1::begin(f.b, SER) == 0);
  f.read(f.a, "x");
  f.write(f.b, "x", "b");
  CHECK(finish(f.b) == 0);
  REQUIRE(sm1::begin(f.c, SER, true) == 0);
  CHECK(f.read(f.c, "x") == "b");
  f.write(f.a, "y", "a");
  CHECK(finish(f.a) == 0);
  CHECK(tracked(f.c));
  CHECK(f.read(f.c, "y") == "0");
  CHECK(finish(f.c) == sm1::SM_ERR_SERIALIZATION);
}

TEST_CASE("a pivot keeps its edge to a T3 whose node is freed") {
  // Verify the anomaly fails once a GC run has freed T3's node, as the
  // worker's does between two transactions (ISSUE 1.32): with T1
  // declared read-only and not.
  // 1. A reads x; B writes x and commits: A -> B.
  // 2. C begins after B's commit, and sees B's value of x.
  // 3. A writes y and commits: no snapshot is older than B's commit.
  // 4. Run GC: B's node goes, and A's stays, as C overlaps A.
  // 5. C reads y, stepping past A's version: C -> A, and A -> B is
  //    remembered, so C is doomed and fails at its commit.
  for (bool read_only : {false, true}) {
    CAPTURE(read_only);
    ssi_fixture_t f;
    REQUIRE(sm1::begin(f.a, SER) == 0);
    REQUIRE(sm1::begin(f.b, SER) == 0);
    f.read(f.a, "x");
    f.write(f.b, "x", "b");
    CHECK(finish(f.b) == 0);
    REQUIRE(sm1::begin(f.c, SER, read_only) == 0);
    CHECK(f.read(f.c, "x") == "b");
    f.write(f.a, "y", "a");
    CHECK(finish(f.a) == 0);
    sm1_internal::gc_run_once(f.c->db);
    {
      std::lock_guard<std::mutex> guard(f.c->db->ssi_mu);
      CHECK(f.c->db->ssi_nodes.size() == 2);
    }
    CHECK(f.read(f.c, "y") == "0");
    CHECK(finish(f.c) == sm1::SM_ERR_SERIALIZATION);
  }
}

TEST_CASE("a pivot with no edge out spares its reader after a GC run") {
  // Verify that freeing an unrelated node fails no one: the case above
  // without A's read of x, so that A has no edge out.
  // 1. B writes x and commits while A runs; C begins after it.
  // 2. A writes y and commits; a GC run frees B's node.
  // 3. C reads y, stepping past A's version, and commits.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  REQUIRE(sm1::begin(f.b, SER) == 0);
  f.write(f.b, "x", "b");
  CHECK(finish(f.b) == 0);
  REQUIRE(sm1::begin(f.c, SER) == 0);
  CHECK(f.read(f.c, "x") == "b");
  f.write(f.a, "y", "a");
  CHECK(finish(f.a) == 0);
  sm1_internal::gc_run_once(f.c->db);
  CHECK(f.read(f.c, "y") == "0");
  CHECK(finish(f.c) == 0);
}

TEST_CASE("an SIREAD on keys not stored makes edges as a scan's range") {
  // Verify ssi_read_range and ssi_write_key, a tree's SSI (../BTREEINDEX.md
  // §13).
  // 1. A reads the range [e, m) of keys no version holds, and writes x.
  // 2. B reads x, and writes the key g, in A's range, that is no
  //    version either: A -> B and B -> A, a write skew.
  // 3. A commits; B, second, fails. A key outside the range makes no
  //    edge: run again with B writing z, and both commit.
  for (const char *key : {"g", "z"}) {
    CAPTURE(key);
    ssi_fixture_t f;
    REQUIRE(sm1::begin(f.a, SER) == 0);
    REQUIRE(sm1::begin(f.b, SER) == 0);
    REQUIRE(sm1::ssi_read_range(f.a, f.store, "e", 1, 1, "m", 1, 0) == 0);
    f.read(f.b, "x");
    f.write(f.a, "x", "a");
    f.write(f.b, "y", "b");
    REQUIRE(sm1::ssi_write_key(f.b, f.store, key) == 0);
    CHECK(finish(f.a) == 0);
    CHECK(finish(f.b) ==
          (std::string(key) == "g" ? sm1::SM_ERR_SERIALIZATION : 0));
  }
}

TEST_CASE("read-only transactions leave nothing where none writes") {
  // Verify that a transaction that wrote nothing goes with its SIREAD
  // entries though no later commit moves the watermark (ISSUE.md 1.113):
  // it is a T1 only for a T2 whose snapshot is older than its own.
  // 1. Commit 5 transactions that read a row and scan. Each, at its end,
  //    leaves the tracker empty.
  // 2. Begin A, which writes nothing. Commit 5 more at A's snapshot: only
  //    A is left.
  // 3. Commit a write, B's, and then a read, C's, at a newer snapshot than
  //    A's: C's node stays, as A may still be its T2.
  // 4. Commit A. Nothing is left once GC has run.
  ssi_fixture_t f;
  const auto nodes = [&] {
    std::lock_guard<std::mutex> guard(f.a->db->ssi_mu);
    return f.a->db->ssi_nodes.size();
  };
  const auto read_all = [&](sm1::session_t *s) {
    REQUIRE(sm1::begin(s, SER) == 0);
    CHECK(f.read(s, "x") == "0");
    sm1::scan_t *cur = nullptr;
    REQUIRE(sm1::scan(s, f.store, nullptr, 0, 1, nullptr, 0, 1, cur) == 0);
    std::string_view k, v;
    while (sm1::scannxt(cur, k, v) == 0) {
    }
    sm1::scanend(cur);
    CHECK(finish(s) == 0);
  };
  for (int i = 0; i < 5; i++) {
    read_all(f.c);
    CHECK(nodes() == 0);
  }
  {
    std::lock_guard<std::mutex> guard(f.a->db->ssi_mu);
    CHECK(f.a->db->ssi_points.empty());
    for (const auto &kv : f.a->db->ssi_ranges) {
      CHECK(kv.second.empty());
    }
  }
  REQUIRE(sm1::begin(f.a, SER) == 0);
  CHECK(f.read(f.a, "y") == "0");
  for (int i = 0; i < 5; i++) {
    read_all(f.c);
    CHECK(nodes() == 1);
  }
  REQUIRE(sm1::begin(f.b, SER) == 0);
  f.write(f.b, "y", "b");
  CHECK(finish(f.b) == 0);
  read_all(f.c);
  CHECK(nodes() == 3);
  CHECK(finish(f.a) == 0);
  sm1_internal::gc_run_once(f.a->db);
  CHECK(nodes() == 0);
}

TEST_CASE("a cleanup spares the node of a transaction still ending") {
  // Verify that another session's cleanup, run between a reader's commit
  // check and its end, does not free the node the session still uses
  // (ISSUE.md 1.113).
  // 1. A reads x, and passes its commit check: its node is committed, and
  //    the watermark is A's own snapshot, still registered.
  // 2. Run a cleanup, as another transaction's end does: the node stays.
  // 3. A commits, and its node goes.
  ssi_fixture_t f;
  sm1_internal::db_t *db = f.a->db;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  f.read(f.a, "x");
  REQUIRE(sm1_internal::ssi_precommit(f.a, db->visible_ts.load() + 1) == 0);
  sm1_internal::ssi_cleanup(db);
  {
    std::lock_guard<std::mutex> guard(db->ssi_mu);
    REQUIRE(db->ssi_nodes.count(f.a->ssi) == 1);
  }
  CHECK(finish(f.a) == 0);
  std::lock_guard<std::mutex> guard(db->ssi_mu);
  CHECK(db->ssi_nodes.empty());
}

TEST_CASE("a failed prepare leaves no SSI node behind") {
  // Verify a prepare that fails once the SSI check could pass frees
  // the node: a leaked, committed node never ends (ISSUE.md).
  // 1. Fail the prepare of a writer, then of a reader, by the hook.
  // 2. Abort each; the database holds no SSI node.
  // 3. Without the hook, a prepare passes and commits as before.
  ssi_fixture_t f;
  f.a->db->test_prepare_before_ssi = [] { return true; };
  for (bool writes : {true, false}) {
    CAPTURE(writes);
    REQUIRE(sm1::begin(f.a, SER) == 0);
    f.read(f.a, "x");
    if (writes) {
      f.write(f.a, "y", "1");
    }
    CHECK(sm1::prepare(f.a, "g1") == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_IO);
    REQUIRE(sm1::abort(f.a) == 0);
    std::lock_guard<std::mutex> guard(f.a->db->ssi_mu);
    CHECK(f.a->db->ssi_nodes.empty());
  }
  f.a->db->test_prepare_before_ssi = nullptr;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  f.write(f.a, "y", "2");
  REQUIRE(sm1::prepare(f.a, "g1") == 0);
  REQUIRE(sm1::commit_prepared(f.b, "g1") == 0);
}

TEST_CASE("ssi_max_entries must be at least 1, and sets the limit") {
  // Verify the option is checked, and taken, when the database opens.
  // 1. Open with 0: it fails with SM_ERR_INVALID.
  // 2. Open with 7: the database has that limit.
  home_t home;
  REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
  sm1::options_t opt;
  opt.ssi_max_entries = 0;
  CHECK(opendb(home.env(), "db", &opt) == nullptr);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  opt.ssi_max_entries = 7;
  sm1::session_t *s = opendb(home.env(), "db", &opt);
  REQUIRE(s);
  CHECK(s->db->ssi_max == 7);
  sm1::closedb(s);
}

TEST_CASE("past the limit a reader's rows become one range a table") {
  // Verify that ssi_max_entries bounds the entries of a transaction that
  // reads many rows, and that the range they become still meets a write
  // (../XCTMGR.md §7.8).
  // 1. With a limit of 100, A reads 1,000 keys of table "t1" and 1,000 of
  //    "t5", found or not. It never holds more than the limit.
  // 2. B, who reads a row that A writes, writes a key that A read: a write
  //    skew. A commits, and B fails.
  // 3. Again with B writing a key of "t3", between the two tables, that A
  //    did not read: both commit.
  for (const char *key : {"t10500", "t30500"}) {
    CAPTURE(key);
    ssi_fixture_t f;
    sm1_internal::db_t *db = f.a->db;
    set_limit(db, 100);
    REQUIRE(sm1::begin(f.a, SER) == 0);
    REQUIRE(sm1::begin(f.b, SER) == 0);
    size_t most = 0;
    for (const char *table : {"t1", "t5"}) {
      for (int i = 0; i < 1000; i++) {
        std::string k = std::to_string(10000 + i).replace(0, 1, table);
        std::string_view v;
        REQUIRE(sm1::read(f.a, f.store, k, v) != 0);
        most = std::max(most, entries(db));
      }
    }
    CHECK(most <= 100);
    CHECK(f.read(f.b, "x") == "0");
    f.write(f.a, "x", "a");
    REQUIRE(sm1::insert(f.b, f.store, key, "b") == 0);
    CHECK(finish(f.a) == 0);
    CHECK(finish(f.b) ==
          (std::string(key) == "t10500" ? sm1::SM_ERR_SERIALIZATION : 0));
  }
}

TEST_CASE("past the limit an open cursor still narrows its range") {
  // Verify that the limit leaves alone a range that a cursor holds.
  // 1. A opens a cursor on all rows, and reads x with it. Then it reads 50
  //    keys, past a limit of 20.
  // 2. A closes the cursor, which narrows the range to end at x.
  // 3. B, whose read of z A overwrites, writes y: past the range, so no
  //    edge, and both commit.
  ssi_fixture_t f;
  REQUIRE(sm1::begin(f.a, sm1::xctlevel_t::repeatable_read) == 0);
  put(f.a, f.store, "z", "0");
  REQUIRE(sm1::commit(f.a) == 0);
  set_limit(f.a->db, 20);
  REQUIRE(sm1::begin(f.a, SER) == 0);
  REQUIRE(sm1::begin(f.b, SER) == 0);
  sm1::scan_t *cur = nullptr;
  REQUIRE(sm1::scan(f.a, f.store, nullptr, 0, 1, nullptr, 0, 1, cur) == 0);
  std::string_view k, v;
  REQUIRE(sm1::scannxt(cur, k, v) == 0);
  CHECK(k == "x");
  for (int i = 0; i < 50; i++) {
    REQUIRE(sm1::read(f.a, f.store, "aa" + std::to_string(i), v) != 0);
  }
  sm1::scanend(cur);
  CHECK(entries(f.a->db) <= 20);
  CHECK(f.read(f.b, "z") == "0");
  f.write(f.a, "z", "a");
  f.write(f.b, "y", "b");
  CHECK(finish(f.a) == 0);
  CHECK(finish(f.b) == 0);
}

TEST_CASE("past the limit finished writers are merged, and still count") {
  // Verify that writers held by an older transaction do not pile up
  // (ISSUE.md 1.113), and that one merged away still plays each part of a
  // dangerous structure (../XCTMGR.md §7.8).
  // 1. A begins, and reads x. B commits 500 transactions, each of which
  //    reads a key of its own and writes another. With a limit of 100 the
  //    tracker never has more than 30 nodes.
  // 2. Go on in one of four ways:
  //    - T3: C, begun before the 500, wrote q, which D reads, and reads a key
  //      a merged one wrote. D --rw--> C --rw--> merged, so C fails.
  //    - T1: A reads, past it, the write of F, committed after the 500, and
  //      writes a key that a merged one read. merged --rw--> A --rw--> F,
  //      but F committed after the merged one. The summary counts as ending
  //      with its last one, before F too: A commits.
  //    - both: A reads a key a merged one wrote, and writes the key it
  //      read, a write skew: A fails.
  //    - none: A reads a key a merged one wrote, and no more: A commits.
  enum part_t { t3, t1, both, none };
  for (part_t part : {t3, t1, both, none}) {
    CAPTURE(part);
    ssi_fixture_t f;
    sm1_internal::db_t *db = f.a->db;
    set_limit(db, 100);
    REQUIRE(sm1::begin(f.a, SER) == 0);
    CHECK(f.read(f.a, "x") == "0");
    size_t most = 0;
    std::string_view v;
    for (int i = 0; i < 500; i++) {
      const std::string n = std::to_string(1000 + i);
      REQUIRE(sm1::begin(f.b, SER) == 0);
      REQUIRE(sm1::read(f.b, f.store, "r" + n, v) != 0);
      REQUIRE(sm1::insert(f.b, f.store, "w" + n, "b") == 0);
      REQUIRE_MESSAGE(finish(f.b) == 0, sm1::errmsg());
      most = std::max(most, nodes_of(db));
    }
    CHECK(most <= 30);
    int want = 0;
    if (part == t3) {
      // A is C here: D reads what it writes.
      REQUIRE(sm1::insert(f.a, f.store, "q", "a") == 0);
      REQUIRE(sm1::begin(f.c, SER) == 0);
      REQUIRE(sm1::read(f.c, f.store, "q", v) != 0);
      REQUIRE(sm1::read(f.a, f.store, "w1000", v) != 0);
      want = sm1::SM_ERR_SERIALIZATION;
    } else if (part == t1) {
      REQUIRE(sm1::begin(f.b, SER) == 0);
      REQUIRE(sm1::insert(f.b, f.store, "zz", "f") == 0);
      CHECK(finish(f.b) == 0);
      REQUIRE(sm1::read(f.a, f.store, "zz", v) != 0);
      REQUIRE(sm1::insert(f.a, f.store, "r1000", "a") == 0);
    } else {
      REQUIRE(sm1::read(f.a, f.store, "w1000", v) != 0);
      if (part == both) {
        REQUIRE(sm1::insert(f.a, f.store, "r1000", "a") == 0);
        want = sm1::SM_ERR_SERIALIZATION;
      }
    }
    CHECK(finish(f.a) == want);
    if (part == t3) {
      CHECK(finish(f.c) == 0);
    }
    // Nothing is left once no transaction runs.
    sm1_internal::gc_run_once(db);
    CHECK(nodes_of(db) == 0);
    CHECK(entries(db) == 0);
    std::lock_guard<std::mutex> guard(db->ssi_mu);
    CHECK(db->ssi_merged.empty());
  }
}

namespace {

/* Scan store from lo up to, not with, hi, for at most steps rows. */
void scan_some(sm1::session_t *s, uint64_t store, const char *lo,
               const char *hi, int steps) {
  sm1::scan_t *cur = nullptr;
  REQUIRE(sm1::scan(s, store, lo, 1, 1, hi, 1, 0, cur) == 0);
  std::string_view k, v;
  while (steps-- > 0 && sm1::scannxt(cur, k, v) == 0) {
  }
  sm1::scanend(cur);
}

/* Whether a SIREAD range of store holds key. */
bool range_holds(sm1_internal::db_t *db, uint64_t store,
                 const std::string &key) {
  std::lock_guard<std::mutex> guard(db->ssi_mu);
  for (const auto &r : db->ssi_ranges[store]) {
    if ((!r.has_lo || r.lo < key || (r.lo_incl && r.lo == key)) &&
        (!r.has_hi || key < r.hi || (r.hi_incl && r.hi == key))) {
      return true;
    }
  }
  return false;
}

/* A transaction of the random history below. */
struct random_xct_t {
  int id = 0;
  bool read_only = false;
  std::map<int, int> reads; /* key -> the writer whose version it read */
  std::set<int> writes;
};

/* Whether the graph of edges, from each node to those it must precede, has a
   cycle. */
bool has_cycle(const std::map<int, std::set<int>> &edges) {
  // 1. Count the edges into each node.
  std::map<int, int> in;
  for (const auto &[from, to] : edges) {
    in[from];
    for (int t : to) {
      in[t]++;
    }
  }
  // 2. Take away nodes with none, until there are no such.
  std::vector<int> ready;
  for (const auto &[n, c] : in) {
    if (c == 0) {
      ready.push_back(n);
    }
  }
  size_t taken = 0;
  while (!ready.empty()) {
    int n = ready.back();
    ready.pop_back();
    taken++;
    auto it = edges.find(n);
    if (it == edges.end()) {
      continue;
    }
    for (int t : it->second) {
      if (--in[t] == 0) {
        ready.push_back(t);
      }
    }
  }
  // 3. What is left is on a cycle, or after one.
  return taken != in.size();
}

} // namespace

TEST_CASE("a range that a transaction reads again is kept once") {
  // Verify that reading a range again adds no entry, and covers what the
  // reads did and no more (ISSUE.md 2.41).
  // 1. Read a range of keys not stored 100 times: one entry. A longer one
  //    that begins at the same place makes it longer, a shorter one not.
  // 2. Scan to the end 100 times: one entry more. The store's x and y are
  //    in it.
  // 3. Scan again and stop at once: the entry keeps its end.
  // 4. Scan from another key for 1 row, then for 2, then for 1: one entry
  //    more, to the second row.
  // 5. Another transaction's read of the same range is its own.
  // 6. After its entries are made coarser, a read again adds none.
  // 7. Once it aborts, nothing is left.
  ssi_fixture_t f;
  sm1_internal::db_t *db = f.a->db;
  REQUIRE(sm1::begin(f.a, SER) == 0);
  // The store's catalog key is a point entry from the first scan on.
  scan_some(f.a, f.store, "z", "z", 1);
  const size_t none = entries(db);
  const uint64_t tree = f.store + 1000;
  // 1.
  for (int i = 0; i < 100; i++) {
    REQUIRE(sm1::ssi_read_range(f.a, tree, "c", 1, 1, "f", 1, 0) == 0);
  }
  CHECK(none + 1 == entries(db));
  CHECK(!range_holds(db, tree, "f"));
  REQUIRE(sm1::ssi_read_range(f.a, tree, "c", 1, 1, "h", 1, 1) == 0);
  REQUIRE(sm1::ssi_read_range(f.a, tree, "c", 1, 1, "d", 1, 1) == 0);
  CHECK(none + 1 == entries(db));
  CHECK(range_holds(db, tree, "h"));
  CHECK(!range_holds(db, tree, "ha"));
  CHECK(!range_holds(db, tree, "b"));
  // 2.
  for (int i = 0; i < 100; i++) {
    scan_some(f.a, f.store, "w", "zz", 10);
  }
  CHECK(none + 2 == entries(db));
  CHECK(range_holds(db, f.store, "x"));
  CHECK(range_holds(db, f.store, "yy"));
  // 3.
  scan_some(f.a, f.store, "w", "zz", 1);
  CHECK(none + 2 == entries(db));
  CHECK(range_holds(db, f.store, "yy"));
  REQUIRE(sm1::abort(f.a) == 0);
  // 4.
  REQUIRE(sm1::begin(f.a, SER) == 0);
  for (int steps : {1, 2, 1}) {
    scan_some(f.a, f.store, "a", "z", steps);
  }
  const size_t one = entries(db);
  CHECK(range_holds(db, f.store, "y"));
  CHECK(!range_holds(db, f.store, "ya"));
  // 5.
  REQUIRE(sm1::begin(f.b, SER) == 0);
  REQUIRE(sm1::ssi_read_range(f.a, tree, "c", 1, 1, "f", 1, 0) == 0);
  REQUIRE(sm1::ssi_read_range(f.b, tree, "c", 1, 1, "f", 1, 0) == 0);
  CHECK(one + 2 == entries(db));
  // 6.
  set_limit(db, 1);
  REQUIRE(sm1::ssi_read_range(f.a, tree, "j", 1, 1, "k", 1, 0) == 0);
  const size_t coarse = entries(db);
  set_limit(db, 100000);
  for (int i = 0; i < 10; i++) {
    REQUIRE(sm1::ssi_read_range(f.a, tree, "c", 1, 1, "f", 1, 0) == 0);
  }
  CHECK(coarse == entries(db));
  CHECK(range_holds(db, tree, "j"));
  // 7.
  REQUIRE(sm1::abort(f.a) == 0);
  REQUIRE(sm1::abort(f.b) == 0);
  CHECK(0 == entries(db));
}

TEST_CASE("the ranges kept cover the keys that were read, and no others") {
  // Verify the merge of ranges against a list of every range read.
  // 1. Read random ranges of three stores, with each kind of bound, and
  //    some of no key at all.
  // 2. After each, every key is held by a range kept if one read holds it,
  //    and only then.
  // 3. No two ranges kept begin at one place: there are at most as many as
  //    there are places to begin.
  ssi_fixture_t f;
  sm1_internal::db_t *db = f.a->db;
  std::mt19937 rng(7);
  const auto name = [](int k) { return std::string(1, char('a' + k)); };
  const int nkeys = 10;
  for (int round = 0; round < 20; round++) {
    REQUIRE(sm1::begin(f.a, SER) == 0);
    bool held[3][2 * nkeys + 1] = {}; /* keys a, aa, b, ba, ... */
    for (int i = 0; i < 100; i++) {
      const int st = static_cast<int>(rng() % 3);
      const int lo = static_cast<int>(rng() % nkeys);
      const int hi = static_cast<int>(rng() % nkeys);
      const bool has_lo = rng() % 10 != 0, has_hi = rng() % 10 != 0;
      const int lo_incl = rng() % 2, hi_incl = rng() % 2;
      REQUIRE(sm1::ssi_read_range(f.a, 5000 + st,
                                  has_lo ? name(lo).c_str() : nullptr, has_lo,
                                  lo_incl, has_hi ? name(hi).c_str() : nullptr,
                                  has_hi, hi_incl) == 0);
      bool same = true;
      for (int k = 0; k < 2 * nkeys; k++) {
        // Key 2j is name(j), and 2j+1 is just past it.
        held[st][k] |= (!has_lo || k > 2 * lo || (lo_incl && k == 2 * lo)) &&
                       (!has_hi || k < 2 * hi || (hi_incl && k == 2 * hi));
        const std::string key = name(k / 2) + (k % 2 ? "a" : "");
        same = same && held[st][k] == range_holds(db, 5000 + st, key);
      }
      CHECK(same);
    }
    CHECK(entries(db) <= 3 * (2 * nkeys + 2));
    REQUIRE(sm1::abort(f.a) == 0);
  }
}

TEST_CASE("more ranges than the table of them holds are all tracked") {
  // Verify that the table that finds a range read before forgets safely.
  // 1. Read more ranges than it has slots: each has its entry.
  // 2. Read the last one again: no entry more. Read the first again: it may
  //    have one more.
  // 3. Each range still holds its key, and not the one after it.
  ssi_fixture_t f;
  sm1_internal::db_t *db = f.a->db;
  const size_t n = sm1_internal::ssi_starts_t::max_slots + 100;
  const auto read = [&](size_t i) {
    const std::string lo = std::to_string(1000000 + 2 * i);
    REQUIRE(sm1::ssi_read_range(f.a, 5000, lo.data(), lo.size(), 1, lo.data(),
                                lo.size(), 1) == 0);
  };
  REQUIRE(sm1::begin(f.a, SER) == 0);
  for (size_t i = 0; i < n; i++) {
    read(i);
  }
  CHECK(n == entries(db));
  read(n - 1);
  CHECK(n == entries(db));
  read(0);
  CHECK(n + 1 >= entries(db));
  for (size_t i = 0; i < n; i += 1000) {
    CHECK(range_holds(db, 5000, std::to_string(1000000 + 2 * i)));
    CHECK(!range_holds(db, 5000, std::to_string(1000001 + 2 * i)));
  }
  REQUIRE(sm1::abort(f.a) == 0);
}

TEST_CASE("a commit frees the table of a transaction's ranges") {
  // Verify that a committed reader, kept for an older transaction, holds no
  // memory to find its ranges by, and that they still make conflicts
  // (ISSUE.md 2.53).
  // 1. a begins, and stays open: the nodes of those after it are kept.
  // 2. b reads the store, and 1,000 ranges more, and writes x. Its table has
  //    a slot for each.
  // 3. b commits: its table has none, and its ranges are all there.
  // 4. a writes yy, in the range that b scanned. a also read y before c,
  //    which committed before b, wrote it: b -> a -> c, and a fails.
  ssi_fixture_t f;
  sm1_internal::db_t *db = f.a->db;
  const auto slots = [&](size_t *committed) {
    std::lock_guard<std::mutex> guard(db->ssi_mu);
    size_t n = 0;
    for (const auto *node : db->ssi_nodes) {
      n += node->closed.slots();
      *committed += node->committed;
    }
    return n;
  };
  // 1.
  REQUIRE(sm1::begin(f.a, SER) == 0);
  CHECK("0" == f.read(f.a, "y"));
  // c writes y after a read it, for step 4.
  REQUIRE(sm1::begin(f.c, SER) == 0);
  f.write(f.c, "y", "c");
  REQUIRE(sm1::commit(f.c) == 0);
  // 2.
  REQUIRE(sm1::begin(f.b, SER) == 0);
  scan_some(f.b, f.store, "w", "z", 10);
  for (int i = 0; i < 1000; i++) {
    const std::string lo = std::to_string(1000 + i);
    REQUIRE(sm1::ssi_read_range(f.b, 5000, lo.data(), lo.size(), 1, lo.data(),
                                lo.size(), 1) == 0);
  }
  f.write(f.b, "x", "b");
  size_t committed = 0;
  CHECK(1000 <= slots(&committed));
  CHECK(1 == committed);
  // 3.
  const size_t before = entries(db);
  REQUIRE(sm1::commit(f.b) == 0);
  committed = 0;
  CHECK(0 == slots(&committed));
  CHECK(2 == committed);
  CHECK(before == entries(db));
  CHECK(range_holds(db, 5000, "1999"));
  // 4.
  put(f.a, f.store, "yy", "a");
  CHECK(sm1::SM_ERR_SERIALIZATION == finish(f.a));
}

TEST_CASE("a random history is serializable, whatever the limit") {
  // Verify that making entries coarser and merging transactions loses no
  // conflict: a lost one lets a history commit that no serial order gives.
  // 1. Run a random interleaving of transactions in 6 sessions over 12 keys:
  //    each step begins one, reads a key or scans a few, writes, or ends. A
  //    write's value is its transaction's id. A key that another running
  //    transaction wrote is not written, as that would wait.
  // 2. Keep what each committed one read and wrote.
  // 3. Draw the graph: a version's writer precedes its readers and the next
  //    writer, and its readers precede the next writer.
  // 4. Check that it has no cycle.
  // 5. Do it with limits of 1, 60 and 100,000, the last out of reach.
  for (size_t max : {size_t{1}, size_t{60}, size_t{100000}}) {
    CAPTURE(max);
    int cycles = 0, committed = 0, failed = 0, merged = 0;
    for (unsigned seed = 0; seed < 12; seed++) {
      std::mt19937 rng(seed);
      const int nkeys = 12;
      home_t home;
      REQUIRE(sm1::mkdb(home.env(), "db", nullptr) == 0);
      sm1::options_t opt;
      opt.durability_sync = 0;
      opt.ssi_max_entries = static_cast<int>(max);
      std::vector<sm1::session_t *> s;
      for (int i = 0; i < 6; i++) {
        s.push_back(opendb(home.env(), "db", &opt));
        REQUIRE(s.back());
      }
      const auto name = [](int k) { return "k" + std::to_string(100 + k); };
      REQUIRE(sm1::begin(s[0], sm1::xctlevel_t::repeatable_read) == 0);
      const uint64_t store = mkstore(s[0]);
      // Every other key is absent at the start: writer 0 wrote it, or none.
      for (int k = 0; k < nkeys; k += 2) {
        put(s[0], store, name(k).c_str(), "0");
      }
      REQUIRE(sm1::commit(s[0]) == 0);
      std::vector<random_xct_t> now(s.size());
      std::vector<random_xct_t> done;
      std::vector<std::vector<int>> versions(nkeys, {0});
      std::map<int, int> writer; /* key -> the running one that wrote it */
      int next_id = 1;
      const auto forget = [&](size_t i) {
        for (int k : now[i].writes) {
          writer.erase(k);
        }
        now[i] = {};
      };
      for (int step = 0; step < 2500; step++) {
        // Session 0 is slow: its transactions overlap many others.
        size_t i = rng() % 40 == 0 ? 0 : 1 + rng() % (s.size() - 1);
        random_xct_t &t = now[i];
        if (t.id == 0) {
          t.id = next_id++;
          t.read_only = rng() % 5 == 0;
          REQUIRE(sm1::begin(s[i], SER, t.read_only) == 0);
          continue;
        }
        const int k = static_cast<int>(rng() % nkeys);
        const unsigned what = rng() % 10;
        if (what < 3) {
          std::string_view v;
          const int rc = sm1::read(s[i], store, name(k), v);
          REQUIRE_MESSAGE(rc >= 0, sm1::errmsg()); // 1 is no row
          const int id = rc == 0 ? std::stoi(std::string(v)) : 0;
          if (id != t.id) {
            t.reads[k] = id;
          }
        } else if (what < 5) {
          // A scan of up to 3 keys: those absent are read too.
          const int to = std::min(nkeys - 1, k + 2);
          const std::string lo = name(k), hi = name(to);
          sm1::scan_t *c = nullptr;
          REQUIRE(sm1::scan(s[i], store, lo.data(), lo.size(), 1, hi.data(),
                            hi.size(), 1, c) == 0);
          std::map<int, int> got;
          std::string_view key, v;
          while (sm1::scannxt(c, key, v) == 0) {
            got[std::stoi(std::string(key.substr(1))) - 100] =
                std::stoi(std::string(v));
          }
          sm1::scanend(c);
          for (int j = k; j <= to; j++) {
            if (!got.count(j) || got[j] != t.id) {
              t.reads[j] = got.count(j) ? got[j] : 0;
            }
          }
        } else if (what < 8 && !t.read_only) {
          if (writer.count(k) && writer[k] != t.id) {
            continue;
          }
          const std::string v = std::to_string(t.id);
          int rc = sm1::update(s[i], store, name(k), v);
          if (rc != 0 && sm1::errnum() == sm1::SM_ERR_NOTFOUND) {
            rc = sm1::insert(s[i], store, name(k), v);
          }
          if (rc != 0) {
            // First committer wins: the engine ended the transaction, or it
            // is to be aborted.
            REQUIRE_MESSAGE(sm1::retryable(), sm1::errmsg());
            if (s[i]->active) {
              REQUIRE(sm1::abort(s[i]) == 0);
            }
            forget(i);
            continue;
          }
          t.writes.insert(k);
          writer[k] = t.id;
        } else if (what == 8 || rng() % 3 == 0) {
          if (sm1::commit(s[i]) == 0) {
            committed++;
            for (int w : t.writes) {
              versions[w].push_back(t.id);
            }
            done.push_back(t);
          } else {
            REQUIRE_MESSAGE(sm1::errnum() == sm1::SM_ERR_SERIALIZATION,
                            sm1::errmsg());
            failed++;
          }
          forget(i);
          std::lock_guard<std::mutex> guard(s[0]->db->ssi_mu);
          merged += !s[0]->db->ssi_merged.empty();
        }
        entries(s[0]->db);
      }
      for (size_t i = 0; i < s.size(); i++) {
        if (s[i]->active) {
          REQUIRE(sm1::abort(s[i]) == 0);
        }
      }
      // 3. The graph. Writer 0 is the start, and precedes all.
      std::map<int, std::set<int>> edges;
      for (const auto &v : versions) {
        for (size_t j = 1; j < v.size(); j++) {
          edges[v[j - 1]].insert(v[j]);
        }
      }
      for (const random_xct_t &t : done) {
        for (const auto &[k, id] : t.reads) {
          if (id != 0) {
            edges[id].insert(t.id);
          }
          const auto &v = versions[k];
          const auto at = std::find(v.begin(), v.end(), id);
          REQUIRE(at != v.end());
          if (at + 1 != v.end() && *(at + 1) != t.id) {
            edges[t.id].insert(*(at + 1));
          }
        }
      }
      cycles += has_cycle(edges);
      for (sm1::session_t *x : s) {
        sm1::closedb(x);
      }
    }
    MESSAGE("limit " << max << ": " << committed << " committed, " << failed
                     << " failed, " << merged << " ends with merged writers");
    CHECK(cycles == 0);
    CHECK(committed > 1000);
    CHECK((merged > 0) == (max < 100000));
  }
}
