/*
 * Copyright (c) 2027 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_publish.cc -- what other sessions see of the catalog while a
 * transaction's DDL commits (../CATALOG.md §5.2).
 */

#include "db.h"
#include "doctest.h"
#include "sm3.h"

#include <atomic>
#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <vector>

namespace doctest_nosync {

/* Hold every sync of the binary back (doctest_nosync.h, in main.cc). */
extern std::atomic<bool> hold_syncs;
extern std::atomic<int> syncs_held;

} // namespace doctest_nosync

using doctest_nosync::hold_syncs;
using doctest_nosync::syncs_held;

namespace {

/* A loaded catalog with two sessions, a and b. */
class two_t : public db_t {
public:
  /* Initialize and load the catalog; open a and b over it. */
  two_t() {
    sm1::session_t *s = open(), *t = open();
    REQUIRE(sm3::cat_init(env(), "db") == 0);
    REQUIRE(sm3::cat_open(env(), "db", cat) == 0);
    REQUIRE(sm3::session_open(cat, s, a) == 0);
    REQUIRE(sm3::session_open(cat, t, b) == 0);
  }

  /* Close both sessions and the catalog. */
  ~two_t() {
    sm3::session_close(a);
    sm3::session_close(b);
    sm3::cat_close(cat);
  }

  sm3::catalog_t *cat = nullptr;
  sm3::session_t *a = nullptr, *b = nullptr;
};

/* Begin a READ COMMITTED transaction on s: 0 or -1. */
int begin(sm3::session_t *s) {
  return sm3::begin(s, sm1::xctlevel_t::read_committed);
}

/* Create the table name (x int4) in public through s: 0 or -1. */
int create(sm3::session_t *s, const char *name, uint64_t &oid) {
  std::vector<sm3::column_spec_t> cols = {
      {"x", sm2::type_int4.code, -1, false}};
  return sm3::create_table(s, sm3::nsp_public, name, cols, oid);
}

} // namespace

TEST_CASE("a DDL commit at the disk holds up no reader of the catalog") {
  // Verify the catalog's mutex is not held across the WAL sync (issue
  // 2.34), and that the DDL is published whole by the commit's end.
  // 1. Commit the table "t". Then a creates "u", and its commit is held at
  //    the disk.
  // 2. b looks "t" up by name and locks it, and does not see "u": each
  //    ends while the commit is held.
  // 3. Let the sync go: the commit ends, and b sees "u".
  two_t db;
  uint64_t t = 0, u = 0;
  REQUIRE(begin(db.a) == 0);
  REQUIRE(create(db.a, "t", t) == 0);
  REQUIRE(sm3::commit(db.a) == 0);
  REQUIRE(begin(db.a) == 0);
  REQUIRE(create(db.a, "u", u) == 0);

  hold_syncs = true;
  std::future<int> commit =
      std::async(std::launch::async, [&] { return sm3::commit(db.a); });
  for (int i = 0; i < 10000 && syncs_held == 0; i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(syncs_held > 0);
  bool sees_t = false, sees_u = true;
  int rc = -1;
  std::future<void> reader = std::async(std::launch::async, [&] {
    begin(db.b);
    sees_t = sm3::cat_get_table(db.b, sm3::nsp_public, "t") != nullptr;
    sees_u = sm3::cat_get_table(db.b, sm3::nsp_public, "u") != nullptr;
    std::shared_ptr<const sm3::table_def_t> def;
    rc = sm3::cat_lock_table(db.b, t, sm1::SM_LOCKMODE_IS, def);
    sm3::commit(db.b);
  });
  CHECK(reader.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  CHECK(commit.wait_for(std::chrono::milliseconds(0)) !=
        std::future_status::ready);
  hold_syncs = false;
  hold_syncs.notify_all();
  reader.get();
  CHECK(commit.get() == 0);
  CHECK(sees_t);
  CHECK_FALSE(sees_u);
  CHECK(rc == 0);
  REQUIRE(begin(db.b) == 0);
  CHECK(sm3::cat_get_table(db.b, sm3::nsp_public, "u") != nullptr);
  REQUIRE(sm3::commit(db.b) == 0);
}

TEST_CASE("DDL visible in the store is in the catalog in memory") {
  // Verify no session sees a commit's rows and not its definitions.
  // 1. a commits a new sequence 2000 times, naming its oid before it
  //    commits.
  // 2. b reads that sequence's record from the store until it is there,
  //    and then at once by its oid in memory: it is there each time.
  two_t db;
  const int rounds = 2000;
  std::atomic<uint64_t> made{0};
  std::atomic<int> seen{0}, missing{0}, failed{0};
  std::thread reader([&] {
    for (int i = 0; i < rounds; i++) {
      uint64_t oid;
      while ((oid = made.load()) == 0) {
        std::this_thread::yield();
      }
      for (int rc = 1; rc == 1;) {
        sm3::sequence_def_t def;
        failed += begin(db.b) != 0;
        rc = sm3::cat_get_sequence_def(db.b, oid, def);
        if (rc == 0) {
          uint64_t nsp;
          std::string name;
          missing += sm3::cat_get_sequence_name(db.b, oid, nsp, name) != 0;
        }
        failed += rc < 0;
        failed += sm3::commit(db.b) != 0;
      }
      made = 0;
      seen++;
    }
  });
  for (int i = 0; i < rounds; i++) {
    uint64_t oid = 0;
    std::string name = "s" + std::to_string(i);
    failed += begin(db.a) != 0;
    failed += sm3::create_sequence(db.a, sm3::nsp_public, name, 1, 1, oid) != 0;
    made = oid;
    failed += sm3::commit(db.a) != 0;
    while (seen.load() <= i) {
      std::this_thread::yield();
    }
  }
  reader.join();
  CHECK(failed == 0);
  CHECK(missing == 0);
}

TEST_CASE("a name dropped and made again at once keeps its new oid") {
  // Verify publishes run in commit order when one commit waits for the
  // other's transaction.
  // 1. Two sessions take turns 1000 times: one drops the sequence "s" and
  //    commits, and the other makes "s" again until it can, which waits
  //    for the drop's commit.
  // 2. After each turn, "s" is in memory, with the new oid.
  two_t db;
  uint64_t oid = 0;
  REQUIRE(begin(db.a) == 0);
  REQUIRE(sm3::create_sequence(db.a, sm3::nsp_public, "s", 1, 1, oid) == 0);
  REQUIRE(sm3::commit(db.a) == 0);
  int lost = 0, failed = 0;
  for (int i = 0; i < 1000; i++) {
    sm3::session_t *dropper = i % 2 ? db.b : db.a;
    sm3::session_t *maker = i % 2 ? db.a : db.b;
    REQUIRE(begin(dropper) == 0);
    REQUIRE(sm3::drop_sequence(dropper, oid) == 0);
    uint64_t made = 0;
    std::thread t([&] {
      for (int tries = 0; tries < 10000; tries++) {
        if (begin(maker) == 0 &&
            sm3::create_sequence(maker, sm3::nsp_public, "s", 1, 1, made) ==
                0 &&
            sm3::commit(maker) == 0) {
          return;
        }
        sm3::abort(maker);
      }
      made = 0;
    });
    failed += sm3::commit(dropper) != 0;
    t.join();
    uint64_t found = 0;
    REQUIRE(begin(db.a) == 0);
    lost += sm3::cat_get_sequence(db.a, sm3::nsp_public, "s", found) != 0 ||
            found != made;
    REQUIRE(sm3::commit(db.a) == 0);
    REQUIRE(made != 0);
    oid = made;
  }
  CHECK(failed == 0);
  CHECK(lost == 0);
}
