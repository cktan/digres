/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_sequence.cc -- a Sequence against a snapshot (../SEQUENCE.md): it
 * is not transactional, so what a draw sees is the newest state, not the
 * transaction's snapshot.
 */
#include "../src/catalog/internal.h"
#include "db.h"
#include "doctest.h"
#include "sm3.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace {

/* A catalog and sessions a and b on it. */
struct cat_t : db_t {
  cat_t() {
    REQUIRE(sm3::cat_init(env(), "db") == 0);
    REQUIRE(sm3::cat_open(env(), "db", cat) == 0);
    REQUIRE(sm3::session_open(cat, open(), a) == 0);
    REQUIRE(sm3::session_open(cat, open(), b) == 0);
  }
  ~cat_t() {
    sm3::session_close(a);
    sm3::session_close(b);
    sm3::builder_detach(cat);
    sm3::cat_close(cat);
  }
  sm3::catalog_t *cat = nullptr;
  sm3::session_t *a = nullptr, *b = nullptr;
};

} // namespace

TEST_CASE("a sequence dropped since the snapshot is not drawn") {
  // Verify a transaction whose snapshot predates a drop gets no value:
  // a draw reads the newest state, so it does not restart the sequence.
  // 1. Make a sequence and draw three values.
  // 2. a begins at repeatable read, and sees it.
  // 3. b drops it and commits.
  // 4. a draws: SM_ERR_NOTFOUND.
  cat_t f;
  uint64_t q = 0, v = 0;
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::create_sequence(f.a, sm3::nsp_public, "s", 1, 1, q) == 0);
  REQUIRE(sm3::commit(f.a) == 0);
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  for (int i = 0; i < 3; i++) {
    REQUIRE(sm3::nextval(f.a, q, v) == 0);
  }
  REQUIRE(sm3::commit(f.a) == 0);
  CHECK(3u == v);

  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::repeatable_read) == 0);
  uint64_t seen = 0;
  REQUIRE(sm3::cat_get_sequence(f.a, sm3::nsp_public, "s", seen) == 0);
  REQUIRE(sm3::begin(f.b, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::drop_sequence(f.b, q) == 0);
  REQUIRE(sm3::commit(f.b) == 0);
  CHECK(-1 == sm3::nextval(f.a, q, v));
  CHECK(sm1::SM_ERR_NOTFOUND == sm1::errnum());
  sm3::abort(f.a);
}

TEST_CASE("a sequence committed since the snapshot is drawn") {
  // Verify the catalog and a draw agree on a sequence newer than the
  // transaction's snapshot.
  // 1. a begins at repeatable read, and reads something.
  // 2. b makes a sequence and commits.
  // 3. a finds it by name, and draws its first value.
  cat_t f;
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::repeatable_read) == 0);
  std::vector<std::string> names;
  REQUIRE(sm3::cat_list_sequences(f.a, sm3::nsp_public, names) == 0);
  uint64_t q = 0;
  REQUIRE(sm3::begin(f.b, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::create_sequence(f.b, sm3::nsp_public, "late", 1, 1, q) == 0);
  REQUIRE(sm3::commit(f.b) == 0);
  uint64_t seen = 0, v = 0;
  CHECK(0 == sm3::cat_get_sequence(f.a, sm3::nsp_public, "late", seen));
  REQUIRE_MESSAGE(0 == sm3::nextval(f.a, q, v), sm1::errmsg());
  CHECK(1u == v);
  sm3::abort(f.a);
}

TEST_CASE("drop_table passes over a sequence newer than its snapshot") {
  // Verify a sequence the snapshot cannot see does not fail a drop:
  // drop_owned_sequences lists from the shared catalog.
  // 1. Make a table.
  // 2. a begins at repeatable read, and reads.
  // 3. b makes a sequence in the namespace and commits.
  // 4. a drops the table: it must succeed.
  cat_t f;
  std::vector<sm3::column_spec_t> cols = {
      {"id", sm2::type_int4.code, -1, true}};
  uint64_t t = 0, q = 0;
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::create_table(f.a, sm3::nsp_public, "t", cols, t) == 0);
  REQUIRE(sm3::commit(f.a) == 0);
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::repeatable_read) == 0);
  std::vector<std::string> names;
  REQUIRE(sm3::cat_list_sequences(f.a, sm3::nsp_public, names) == 0);
  REQUIRE(sm3::begin(f.b, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::create_sequence(f.b, sm3::nsp_public, "other", 1, 1, q) == 0);
  REQUIRE(sm3::commit(f.b) == 0);
  CHECK_MESSAGE(0 == sm3::drop_table(f.a, t), sm1::errmsg());
  sm3::abort(f.a);
}

TEST_CASE("drop_table drops a sequence made its own since the snapshot") {
  // Verify a table's drop takes the sequences it owns, though the
  // ownership was committed after the drop's snapshot.
  // 1. Make a table t and a free sequence q, committed.
  // 2. a begins at repeatable read, and reads.
  // 3. b makes t own q, and commits.
  // 4. a drops t and commits.
  // 5. q is gone, as t owned it when the drop committed.
  cat_t f;
  std::vector<sm3::column_spec_t> cols = {
      {"id", sm2::type_int4.code, -1, true}};
  uint64_t t = 0, q = 0, seen = 0;
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::create_table(f.a, sm3::nsp_public, "t", cols, t) == 0);
  REQUIRE(sm3::create_sequence(f.a, sm3::nsp_public, "q", 1, 1, q) == 0);
  REQUIRE(sm3::commit(f.a) == 0);
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::repeatable_read) == 0);
  std::vector<std::string> names;
  REQUIRE(sm3::cat_list_sequences(f.a, sm3::nsp_public, names) == 0);
  REQUIRE(sm3::begin(f.b, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE_MESSAGE(sm3::own_sequence(f.b, q, t, 0) == 0, sm1::errmsg());
  REQUIRE(sm3::commit(f.b) == 0);
  REQUIRE_MESSAGE(sm3::drop_table(f.a, t) == 0, sm1::errmsg());
  REQUIRE(sm3::commit(f.a) == 0);
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  CHECK(1 == sm3::cat_get_sequence(f.a, sm3::nsp_public, "q", seen));
  sm3::abort(f.a);
}

TEST_CASE("opening a database drops a sequence whose owner table is gone") {
  // Verify the sweep at open reaps what a crash between a drop's
  // commit and its sweep left (../SEQUENCE.md §3.5).
  // 1. Make a table t and a free sequence q, committed.
  // 2. a begins at repeatable read; b makes t own q and commits.
  // 3. a drops t, with its sweep list emptied as a crash would
  //    leave it, and commits: q is still there, owned by t.
  // 4. Open the database again: q is gone.
  std::vector<sm3::column_spec_t> cols = {
      {"id", sm2::type_int4.code, -1, true}};
  uint64_t t = 0, q = 0, seen = 0;
  cat_t f;
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::create_table(f.a, sm3::nsp_public, "t", cols, t) == 0);
  REQUIRE(sm3::create_sequence(f.a, sm3::nsp_public, "q", 1, 1, q) == 0);
  REQUIRE(sm3::commit(f.a) == 0);
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::repeatable_read) == 0);
  std::vector<std::string> names;
  REQUIRE(sm3::cat_list_sequences(f.a, sm3::nsp_public, names) == 0);
  REQUIRE(sm3::begin(f.b, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::own_sequence(f.b, q, t, 0) == 0);
  REQUIRE(sm3::commit(f.b) == 0);
  REQUIRE(sm3::drop_table(f.a, t) == 0);
  f.a->drop_nsps.clear();
  REQUIRE(sm3::commit(f.a) == 0);
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  CHECK(0 == sm3::cat_get_sequence(f.a, sm3::nsp_public, "q", seen));
  sm3::abort(f.a);

  // Open again: the sweep at open drops q.
  sm3::session_close(f.a);
  sm3::session_close(f.b);
  f.a = f.b = nullptr;
  sm3::builder_detach(f.cat);
  sm3::cat_close(f.cat);
  f.restart();
  REQUIRE_MESSAGE(sm3::cat_open(f.env(), "db", f.cat) == 0, sm1::errmsg());
  REQUIRE(sm3::session_open(f.cat, f.open(), f.a) == 0);
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  CHECK(1 == sm3::cat_get_sequence(f.a, sm3::nsp_public, "q", seen));
  sm3::abort(f.a);
  REQUIRE(sm3::session_open(f.cat, f.open(), f.b) == 0);
}

TEST_CASE("a drop passes over a sequence that goes while it looks") {
  // Verify a sequence that another session drops, at any time in a drop of
  // a table, does not fail the drop (ISSUE.md 1.55).
  // 1. Make a table t of two columns, and 200 sequences that no table owns.
  // 2. b makes and drops a sequence whose name sorts last, over and over.
  // 3. For a second, a drops t, drops its column v, and sweeps for orphan
  //    sequences, and aborts each time: none fails.
  cat_t f;
  std::vector<sm3::column_spec_t> cols = {
      {"id", sm2::type_int4.code, -1, true},
      {"v", sm2::type_int4.code, -1, false}};
  uint64_t t = 0, q = 0;
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::create_table(f.a, sm3::nsp_public, "t", cols, t) == 0);
  for (int i = 0; i < 200; i++) {
    REQUIRE(sm3::create_sequence(f.a, sm3::nsp_public, "s" + std::to_string(i),
                                 1, 1, q) == 0);
  }
  REQUIRE(sm3::commit(f.a) == 0);
  // 2.
  std::atomic<bool> stop{false};
  std::atomic<int> dropped{0};
  std::string failed;
  std::thread other([&] {
    while (!stop.load() && failed.empty()) {
      uint64_t mine = 0;
      if (sm3::begin(f.b, sm1::xctlevel_t::read_committed) != 0 ||
          sm3::create_sequence(f.b, sm3::nsp_public, "z", 1, 1, mine) != 0 ||
          sm3::commit(f.b) != 0 ||
          sm3::begin(f.b, sm1::xctlevel_t::read_committed) != 0 ||
          sm3::drop_sequence(f.b, mine) != 0 || sm3::commit(f.b) != 0) {
        failed = std::string("b: ") + sm1::errmsg();
      }
      dropped++;
    }
  });
  // 3.
  int bad = 0, ran = 0;
  std::string why;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (std::chrono::steady_clock::now() < end) {
    for (int what = 0; what < 3; what++, ran++) {
      if (sm3::begin(f.a, sm1::xctlevel_t::read_committed) != 0 ||
          (what == 0 ? sm3::drop_table(f.a, t)
           : what == 1
               ? sm3::drop_column(f.a, t, "v")
               : sm3::reap_orphan_sequences(f.a, sm3::nsp_public)) != 0) {
        bad++;
        why = std::to_string(what) + ": " + sm1::errmsg();
      }
      sm3::abort(f.a);
    }
  }
  stop = true;
  other.join();
  CHECK_MESSAGE(failed.empty(), failed);
  CHECK(dropped > 0);
  CHECK_MESSAGE(bad == 0, bad, " of ", ran, " failed: ", why);
}

TEST_CASE("a drop that waits for a drop of its sequence goes on") {
  // Verify a table's drop whose snapshot says that the table owns a
  // sequence, which another session is dropping, goes on once the sequence
  // is gone (ISSUE.md 1.55).
  // 1. Make a table t that owns a sequence q. a begins a statement, and
  //    reads.
  // 2. b makes q no table's, and commits. It drops q, and does not commit.
  // 3. a drops t in a thread, and waits for q's record.
  // 4. b commits: a's drop succeeds, and t is gone.
  cat_t f;
  std::vector<sm3::column_spec_t> cols = {
      {"id", sm2::type_int4.code, -1, true}};
  uint64_t t = 0, q = 0;
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::create_table(f.a, sm3::nsp_public, "t", cols, t) == 0);
  REQUIRE(sm3::create_sequence(f.a, sm3::nsp_public, "q", 1, 1, q) == 0);
  REQUIRE(sm3::own_sequence(f.a, q, t, 0) == 0);
  REQUIRE(sm3::commit(f.a) == 0);
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::stmt_begin(f.a) == 0);
  sm3::sequence_def_t def;
  REQUIRE(sm3::cat_get_sequence_def(f.a, q, def) == 0);
  // 2.
  REQUIRE(sm3::begin(f.b, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::own_sequence(f.b, q, 0, 0) == 0);
  REQUIRE(sm3::commit(f.b) == 0);
  REQUIRE(sm3::begin(f.b, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::drop_sequence(f.b, q) == 0);
  // 3.
  std::atomic<bool> done{false};
  int rc = -1;
  std::string why;
  std::thread drop([&] {
    rc = sm3::drop_table(f.a, t);
    if (rc != 0) {
      why = sm1::errmsg();
    }
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(!done);
  // 4.
  CHECK(sm3::commit(f.b) == 0);
  drop.join();
  REQUIRE_MESSAGE(rc == 0, why);
  REQUIRE_MESSAGE(sm3::commit(f.a) == 0, sm1::errmsg());
  REQUIRE(sm3::begin(f.a, sm1::xctlevel_t::read_committed) == 0);
  CHECK(!sm3::cat_get_table(f.a, t));
  sm3::abort(f.a);
}
