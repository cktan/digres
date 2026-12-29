/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_analyze_stop.cc -- an analyze stops for an interrupt wherever it
 * is (ISSUE.md 1.36), and leaves nothing behind.
 */

#include "../src/colstore/colstore.h"
#include "analyze.h"
#include "db.h"
#include "doctest.h"
#include "sm3.h"
#include "sm_sys.h"

#include <algorithm>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace {

constexpr uint32_t stop_bit = 1u << 7;

/* The times this thread asked whether to stop, and the last to go on. */
thread_local uint64_t asked = 0;
thread_local uint64_t go_on = 0;

/* The host's answer: stop once the thread asked more than go_on times. */
bool stop_after() { return ++asked > go_on; }

/*
 * While it lives, an interrupt is pending in this thread, and what the
 * thread runs is to stop as it asks for the n + 1st time.
 */
class stop_at_t {
public:
  /* Raise the interrupt, to stop after n answers to go on. */
  explicit stop_at_t(uint64_t n) : m_mask(sm_wait_mask()) {
    asked = 0;
    go_on = n;
    sm_set_wait_mask(stop_bit);
    sm_set_stop_fn(stop_after);
    sm_interrupt_self(stop_bit);
  }

  /* Take the interrupt, and set the thread as it was. */
  ~stop_at_t() {
    sm_take(stop_bit);
    sm_set_stop_fn(nullptr);
    sm_set_wait_mask(m_mask);
  }

private:
  uint32_t m_mask;
};

/* The rows of each table below, and those of a row group. */
constexpr int32_t nrows = 1000;
constexpr int32_t rows_per_rg = 100;

/* A catalog on a fresh database, and a session ss on it. */
class stop_db_t : public db_t {
public:
  /* Initialize the catalog, with an evaluator that keys a row by a % 10. */
  stop_db_t() {
    REQUIRE(sm3::cat_init(env(), "db") == 0);
    REQUIRE(sm3::cat_open(env(), "db", cat) == 0);
    REQUIRE(sm3::cat_set_rg_rows(cat, rows_per_rg) == 0);
    REQUIRE(sm3::cat_set_evaluator(cat, [](const sm3::table_def_t &,
                                           const sm3::index_def_t &,
                                           std::span<const sm2::datum_t> values,
                                           std::span<const bool>, bool &,
                                           std::vector<std::string> &out,
                                           std::span<bool> out_null) {
              int32_t m = sm2::datum_to_int32(values[0]) % 10;
              out[0].assign(reinterpret_cast<const char *>(&m), 4);
              out_null[0] = false;
              return 0;
            }) == 0);
    REQUIRE(sm3::session_open(cat, open(), ss) == 0);
  }

  /* Close the session and the catalog. */
  ~stop_db_t() {
    sm3::session_close(ss);
    sm3::cat_close(cat);
  }

  /* Begin a transaction, and open the table oid in it. */
  sm3::table_t *begin(uint64_t oid, sm1::lockmode_t mode) {
    REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss, oid, mode, t) == 0);
    return t;
  }

  /*
   * Make the table name (a int4, b text): with keyed, a primary key on a
   * and an index on an expression. Its oid.
   */
  uint64_t make(const char *name, bool keyed, bool column_store) {
    std::vector<sm3::column_spec_t> cols = {
        {"a", sm2::type_int4.code, -1, true},
        {"b", sm2::type_text.code, -1, false}};
    uint64_t oid = 0, ix = 0;
    REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm3::create_table(ss, sm3::nsp_public, name, cols, oid,
                              column_store) == 0);
    if (keyed) {
      std::vector<sm3::index_key_spec_t> on_a = {
          {0, false, false, std::nullopt}};
      std::vector<sm3::index_key_spec_t> expr = {
          {-1, false, false, std::nullopt, sm2::type_int4.code, -1}};
      std::vector<int32_t> reads = {0};
      REQUIRE(sm3::create_index(ss, oid, "k_pkey", on_a, {}, true, ix, true,
                                true) == 0);
      REQUIRE(sm3::create_index(ss, oid, "k_mod10", expr, {}, false, "mod10",
                                reads, ix) == 0);
    }
    REQUIRE(sm3::commit(ss) == 0);
    return oid;
  }

  /*
   * Put rows (i, a text) in the table oid, committed: by a bulk load, whose
   * rows a column store table keeps in row groups, or by inserts, which it
   * keeps in its delta store.
   */
  void fill(uint64_t oid, int32_t first, int32_t last, bool load) {
    sm3::table_t *t = begin(oid, sm1::SM_LOCKMODE_IX);
    sm3::loader_t *l = nullptr;
    if (load) {
      REQUIRE(sm3::tbl_load_open(t, l) == 0);
    }
    for (int32_t i = first; i <= last; i++) {
      std::string b = sm2::make_varlena("row " + std::to_string(i));
      sm2::datum_t d[2] = {sm2::datum_from_int32(i),
                           sm2::datum_from_ptr(b.data())};
      bool null[2] = {false, false};
      uint64_t id = 0;
      REQUIRE((load ? sm3::tbl_load_add(l, d, null, id)
                    : sm3::tbl_insert(t, d, null, id)) == 0);
    }
    if (load) {
      REQUIRE(sm3::tbl_load_close(l) == 0);
    }
    sm3::tbl_close(t);
    REQUIRE(sm3::commit(ss) == 0);
  }

  sm3::catalog_t *cat = nullptr;
  sm3::session_t *ss = nullptr;
};

} // namespace

TEST_CASE("an analyze stops for an interrupt wherever it is") {
  // Verify each long loop of an analyze looks for an interrupt, and that
  // one that stops records nothing and can be called again.
  // 1. Make three tables of 1,000 rows: a row store table with no key; one
  //    with a primary key and an index on an expression; and a column
  //    store table with half its rows in row groups, half in the delta
  //    store.
  // 2. Analyze each with an interrupt pending that stops nothing. The
  //    analyze ends, and it asked at least once a row in each of its
  //    loops. Roll back.
  // 3. Stop an analyze at the first look, at the last, and at 40 between.
  //    Each fails with SM_ERR_INTERRUPTED, and the table has no
  //    statistics.
  // 4. In the transaction of the last that stopped, analyze again with no
  //    interrupt: it records the 1,000 rows.
  stop_db_t db;
  struct {
    uint64_t oid;
    uint64_t least; /* the least looks of a whole analyze */
  } tables[3];
  // The sample's read, then for each of the two columns the values' and
  // the keys' loops.
  tables[0] = {db.make("h", false, false), 5 * nrows};
  db.fill(tables[0].oid, 1, nrows, false);
  // A table this small is read twice, by the pilot and whole; and there are
  // the index's evaluation, and its keys.
  tables[1] = {db.make("k", true, false), 8 * nrows};
  db.fill(tables[1].oid, 1, nrows, false);
  // The read is of the row groups, then of the delta store's rows; the
  // sample is of the rows each row group stores for it.
  constexpr int rgs = nrows / 2 / rows_per_rg;
  tables[2] = {db.make("c", false, true),
               rgs + nrows / 2 + 4 * rgs * int(sm3::rg_stats_rows)};
  db.fill(tables[2].oid, 1, nrows / 2, true);
  db.fill(tables[2].oid, nrows / 2 + 1, nrows, false);

  for (const auto &[oid, least] : tables) {
    CAPTURE(oid);
    // An analyze of the table open as t, that stops after n looks.
    auto analyze = [](sm3::table_t *t, uint64_t n) {
      std::mt19937_64 rng(7);
      stop_at_t stop(n);
      return sm3::analyze_table(t, 10, rng);
    };
    // 2. Never stopped.
    sm3::table_t *t = db.begin(oid, sm1::SM_LOCKMODE_IS);
    REQUIRE_MESSAGE(analyze(t, UINT64_MAX) == 0, sm1::errmsg());
    const uint64_t looks = asked;
    CHECK(looks >= least);
    sm3::tbl_close(t);
    REQUIRE(sm3::abort(db.ss) == 0);

    // 3. Stopped at a look.
    for (uint64_t i = 0; i <= 41; i++) {
      const uint64_t n = i * (looks - 1) / 41;
      CAPTURE(n);
      t = db.begin(oid, sm1::SM_LOCKMODE_IS);
      CHECK(analyze(t, n) == -1);
      CHECK(sm1::errnum() == sm1::SM_ERR_INTERRUPTED);
      std::shared_ptr<const sm3::stats_t> st;
      CHECK(sm3::cat_get_stats(db.ss, oid, st) == 0);
      CHECK(st == nullptr);
      if (i < 41) {
        sm3::tbl_close(t);
        REQUIRE(sm3::abort(db.ss) == 0);
      }
    }

    // 4. Again, in the same transaction.
    std::mt19937_64 rng(7);
    REQUIRE_MESSAGE(sm3::analyze_table(t, 10, rng) == 0, sm1::errmsg());
    sm3::tbl_close(t);
    std::shared_ptr<const sm3::stats_t> st;
    REQUIRE(sm3::cat_get_stats(db.ss, oid, st) == 0);
    REQUIRE(st != nullptr);
    CHECK(st->live_rows == double(nrows));
    REQUIRE(sm3::commit(db.ss) == 0);
  }
}

TEST_CASE("an analyze's sort orders as std::sort, and stops in a merge") {
  // Verify analyze_sort past one piece, where it merges.
  // 1. Sort 0, 1, a piece, a piece and one, and five pieces and seven of
  //    random numbers, held in strings: each is as std::sort has it.
  // 2. With an interrupt that stops it after the pieces, in a merge, it
  //    fails with SM_ERR_INTERRUPTED.
  std::mt19937_64 rng(3);
  auto random = [&rng](size_t n) {
    std::vector<std::string> v(n);
    for (std::string &s : v) {
      s = std::to_string(rng() % 100000) + " and more than fits in place";
    }
    return v;
  };
  const size_t piece = sm3::sort_piece;
  for (size_t n : {size_t(0), size_t(1), piece, piece + 1, 5 * piece + 7}) {
    CAPTURE(n);
    std::vector<std::string> v = random(n), want = v;
    std::sort(want.begin(), want.end());
    REQUIRE(sm3::analyze_sort(v, std::less<std::string>()) == 0);
    CHECK((v == want));
  }

  std::vector<std::string> v = random(2 * piece);
  stop_at_t stop(1000);
  CHECK(sm3::analyze_sort(v, std::less<std::string>()) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INTERRUPTED);
}
