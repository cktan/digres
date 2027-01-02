/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_tree_index.cc -- an index rel over a tree (../BTREEINDEX.md §11.3
 * step 6): the same scans as an index of sm1's entries, over the
 * same entries, and what a tree does apart from them.
 */

#include "datums.h"
#include "db.h"
#include "doctest.h"
#include "gen.h"

#include "sm1.h"
#include "sm2.h"

#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace {

/* Open an index, a tree or not, made if a tree; it must open. */
sm2::index_t *open_kind(db_t &db, sm1::session_t *s,
                        const std::vector<sm2::key_column_t> &key, bool unique,
                        uint16_t relid, bool tree) {
  sm2::index_t *ix = nullptr;
  REQUIRE_MESSAGE(sm2::idx_open(s, db.store(), relid, key, unique, {}, false,
                                ix, tree) == 0,
                  sm1::errmsg());
  if (tree) {
    REQUIRE_MESSAGE(sm2::idx_create(ix) == 0, sm1::errmsg());
  }
  return ix;
}

/* A keyless row's key: its _id, 8 bytes big-endian. */
std::string row_of(uint64_t id) {
  std::string r(8, '\0');
  for (int i = 0; i < 8; i++) {
    r[i] = static_cast<char>(id >> (56 - 8 * i));
  }
  return r;
}

/* Every entry a scan between lo and hi yields, as _ids in order. */
std::vector<uint64_t> ids_of(sm2::index_t *ix, const sm2::bound_t *lo,
                             const sm2::bound_t *hi) {
  sm2::index_scan_t *scan = nullptr;
  REQUIRE_MESSAGE(sm2::idx_scan(ix, lo, hi, scan) == 0, sm1::errmsg());
  std::vector<uint64_t> out;
  uint64_t id;
  bool cut;
  std::string_view value;
  int rc;
  while ((rc = sm2::idx_scannxt(scan, id, cut, value)) == 0) {
    out.push_back(id);
  }
  CHECK(1 == rc);
  sm2::idx_scanend(scan);
  return out;
}

} // namespace

TEST_CASE("tree index: a load reports writes to a committed SSI reader") {
  // Verify a load retains a committed index reader's SSI dependency.
  // 1. Create an empty tree and a second store.
  // 2. The loader reads the second store in its serializable snapshot.
  // 3. Another transaction scans the tree.
  // 4. Insert into the second store in that transaction.
  // 5. Commit that transaction.
  // 6. Build the loaded tree.
  // 7. Require the loader's commit to fail serialization.
  for (bool unique : {false, true}) {
    CAPTURE(unique);
    db_t db;
    auto *reader = db.open();
    auto *writer = db.open();
    std::vector<sm2::key_column_t> cols = {
        {&sm2::type_int4, -1, nullptr, false, false}};
    REQUIRE(0 == sm1::begin(reader, sm1::xctlevel_t::read_committed));
    auto *a = open_kind(db, reader, cols, unique, 2, true);
    uint64_t other;
    REQUIRE(0 == sm1::mkstore(reader, other));
    REQUIRE(0 == sm1::commit(reader));
    sm2::index_t *b = nullptr;
    REQUIRE(0 == sm2::idx_open(writer, db.store(), 2, cols, unique, {}, false,
                               b, true));

    REQUIRE(0 == sm1::begin(writer, sm1::xctlevel_t::serializable));
    sm1::scan_t *scan = nullptr;
    REQUIRE(0 == sm1::scan(writer, other, nullptr, 0, 1, nullptr, 0, 0, scan));
    std::string_view scanned_key, scanned_value;
    REQUIRE(1 == sm1::scannxt(scan, scanned_key, scanned_value));
    sm1::scanend(scan);
    REQUIRE(0 == sm1::begin(reader, sm1::xctlevel_t::serializable));
    CHECK(ids_of(a, nullptr, nullptr).empty());
    REQUIRE(0 == sm1::insert(reader, other, "y", "value"));
    REQUIRE(0 == sm1::commit(reader));

    sm1::loader_t *load = nullptr;
    REQUIRE(0 == sm1::load_open(writer, db.store(), load));
    size_t entries, pages;
    REQUIRE(0 == sm2::idx_load_tree(b, load, entries, pages));
    sm2::datum_t value[] = {sm2::datum_from_int32(7)};
    bool nulls[] = {false};
    REQUIRE(0 ==
            sm2::idx_load(b, load, entries, value, nulls, row_of(1), {}, {}));
    REQUIRE(0 == sm2::idx_load_build(b, load, entries, pages));
    REQUIRE(0 == sm1::load_close(load));
    REQUIRE(0 == sm2::idx_load_root(b));
    CHECK(-1 == sm1::commit(writer));
    CHECK(sm1::SM_ERR_SERIALIZATION == sm1::errnum());
    sm2::idx_close(a);
    sm2::idx_close(b);
  }
}

TEST_CASE("tree index: scans give what sm1's entries give") {
  // Verify a tree's scans against an index of sm1's entries.
  // 1. Open two indexes on (int4, text), one a tree with small pages
  //    so it is several levels deep, and insert the same 3,000
  //    random entries, nulls among them, into both.
  // 2. Between random bounds, on one column or two, inclusive or
  //    not, either end open, the two scans give the same _ids.
  // 3. A seek forward gives the same as the other's.
  // 4. So does a seek in a range with two ends, short enough that one
  //    batch often holds the end (../../../ISSUE.md, 1.93).
  db_t db;
  sm1::session_t *s = db.open();
  std::vector<sm2::key_column_t> cols = {
      {&sm2::type_int4, -1, nullptr, false, false},
      {&sm2::type_text, -1, nullptr, true, false}};
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  sm2::index_t *a = open_kind(db, s, cols, false, 1, false);
  sm2::index_t *b = open_kind(db, s, cols, false, 2, true);
  std::mt19937_64 rng(42);
  std::vector<int32_t> n_of(3001);
  for (uint64_t id = 1; id <= 3000; id++) {
    int32_t n = static_cast<int32_t>(rng() % 200);
    n_of[id] = n;
    std::string t = "t" + std::to_string(rng() % 50);
    sm2::datum_t d[2] = {sm2::datum_from_int32(n), 0};
    std::string v = sm2::make_varlena(t);
    d[1] = sm2::datum_from_ptr(v.data());
    bool isnull[2] = {0 == id % 97, 0 == id % 89};
    std::string row = row_of(id);
    for (sm2::index_t *ix : {a, b}) {
      REQUIRE_MESSAGE(sm2::idx_insert(ix, d, isnull, row, {}, {}) == 0,
                      sm1::errmsg());
    }
  }
  for (int round = 0; round < 300; round++) {
    CAPTURE(round);
    int32_t lo_n = static_cast<int32_t>(rng() % 210);
    int32_t hi_n = lo_n + static_cast<int32_t>(rng() % 40);
    std::string lo_t = sm2::make_varlena("t" + std::to_string(rng() % 50));
    sm2::datum_t lo_d[2] = {sm2::datum_from_int32(lo_n),
                            sm2::datum_from_ptr(lo_t.data())};
    sm2::datum_t hi_d[1] = {sm2::datum_from_int32(hi_n)};
    bool nn[2] = {false, false};
    size_t lo_cols = 1 + rng() % 2;
    sm2::bound_t lo{std::span(lo_d, lo_cols), std::span(nn, lo_cols),
                    0 == rng() % 2};
    sm2::bound_t hi{std::span(hi_d, 1), std::span(nn, 1), 0 == rng() % 2};
    const sm2::bound_t *l = 0 == rng() % 5 ? nullptr : &lo;
    const sm2::bound_t *h = 0 == rng() % 5 ? nullptr : &hi;
    CHECK(ids_of(a, l, h) == ids_of(b, l, h));
  }
  // A seek forward, on both.
  sm2::datum_t at[1] = {sm2::datum_from_int32(100)};
  bool nn[1] = {false};
  sm2::bound_t seek{std::span(at, 1), std::span(nn, 1), true};
  std::vector<uint64_t> got[2];
  int k = 0;
  for (sm2::index_t *ix : {a, b}) {
    sm2::index_scan_t *scan = nullptr;
    REQUIRE(sm2::idx_scan(ix, nullptr, nullptr, scan) == 0);
    uint64_t id;
    bool cut;
    std::string_view value;
    for (int i = 0; i < 10; i++) {
      REQUIRE(0 == sm2::idx_scannxt(scan, id, cut, value));
    }
    REQUIRE(0 == sm2::idx_scan_seek(scan, seek));
    while (0 == sm2::idx_scannxt(scan, id, cut, value)) {
      got[k].push_back(id);
    }
    sm2::idx_scanend(scan);
    k++;
  }
  CHECK(got[0] == got[1]);
  // A seek forward in a range, on both, past the entries read.
  for (int round = 0; round < 100; round++) {
    CAPTURE(round);
    int32_t from = static_cast<int32_t>(rng() % 180);
    sm2::datum_t lo_d[1] = {sm2::datum_from_int32(from)};
    sm2::datum_t hi_d[1] = {
        sm2::datum_from_int32(from + 2 + static_cast<int32_t>(rng() % 10))};
    sm2::bound_t lo{std::span(lo_d, 1), std::span(nn, 1), true};
    sm2::bound_t hi{std::span(hi_d, 1), std::span(nn, 1), 0 == rng() % 2};
    const int reads = 1 + static_cast<int>(rng() % 5);
    const int32_t skip = 1 + static_cast<int32_t>(rng() % 4);
    std::vector<uint64_t> ids[2];
    k = 0;
    for (sm2::index_t *ix : {a, b}) {
      sm2::index_scan_t *scan = nullptr;
      REQUIRE(sm2::idx_scan(ix, &lo, &hi, scan) == 0);
      uint64_t id;
      bool cut;
      std::string_view value;
      for (int i = 0; i < reads; i++) {
        REQUIRE(0 == sm2::idx_scannxt(scan, id, cut, value));
      }
      at[0] = sm2::datum_from_int32(n_of[id] + skip);
      REQUIRE_MESSAGE(0 == sm2::idx_scan_seek(scan, seek), sm1::errmsg());
      int rc;
      while (0 == (rc = sm2::idx_scannxt(scan, id, cut, value))) {
        ids[k].push_back(id);
      }
      CHECK(1 == rc);
      sm2::idx_scanend(scan);
      k++;
    }
    CHECK(ids[0] == ids[1]);
  }
  REQUIRE(sm1::commit(s) == 0);
  sm2::idx_close(a);
  sm2::idx_close(b);
}

TEST_CASE("an index cursor seeks forward only, whatever the index's kind") {
  // Verify both kinds of index refuse the same seeks, and that a refused
  // one leaves the cursor where it is (../../../ISSUE.md, 7.1).
  // 1. Insert 10 to 90 into an index, and open a cursor from 20 up.
  // 2. A seek to 10, before the cursor's start, fails. It reads 20.
  // 3. A seek to 10 or to 20, not past the last entry, fails; one past
  //    20 gives 30.
  // 4. A seek to 60, and then one to 50, before the last seek, fails. A
  //    second seek to 60 is none back. It reads 60, and then 70.
  // 5. A seek past the last entry gives the end. Then any seek fails.
  // 6. A tree's cursor aimed at a new range starts anew: a seek in it
  //    works, though it is before the last entry of the old one.
  db_t db;
  sm1::session_t *s = db.open();
  const std::vector<sm2::key_column_t> cols = {
      {&sm2::type_int4, -1, nullptr, false, false}};
  uint16_t relid = 1;
  for (bool tree : {false, true}) {
    for (bool unique : {false, true}) {
      CAPTURE(tree);
      CAPTURE(unique);
      REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
      sm2::index_t *ix = open_kind(db, s, cols, unique, relid++, tree);
      bool nn[1] = {false};
      for (int32_t v = 10; v <= 90; v += 10) {
        sm2::datum_t d[1] = {sm2::datum_from_int32(v)};
        const std::string row = sm2::id_key(static_cast<uint64_t>(v));
        // A unique tree's insert alone has a check: no key is twice here.
        REQUIRE((tree && unique
                     ? sm2::idx_insert_unique(
                           ix, d, nn, row, {}, {},
                           [](std::string_view, std::string_view) { return 1; })
                     : sm2::idx_insert(ix, d, nn, row, {}, {})) == 0);
      }
      sm2::datum_t at[1];
      auto bound = [&](int32_t v, bool inclusive) {
        at[0] = sm2::datum_from_int32(v);
        return sm2::bound_t{at, nn, inclusive};
      };
      sm2::index_scan_t *scan = nullptr;
      sm2::bound_t lo = bound(20, true);
      REQUIRE(sm2::idx_scan(ix, &lo, nullptr, scan) == 0);
      auto seek = [&](int32_t v, bool inclusive = true) {
        bool widened = true;
        int rc = sm2::idx_scan_seek(scan, bound(v, inclusive), &widened);
        if (rc != 0) {
          CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
          return false;
        }
        CHECK(!widened);
        return true;
      };
      // The next entry's _id, or 0 at the end.
      auto next = [&]() -> uint64_t {
        uint64_t id = 0;
        bool cut;
        std::string_view value;
        int rc = sm2::idx_scannxt(scan, id, cut, value);
        REQUIRE(rc >= 0);
        return rc == 0 ? id : 0;
      };
      CHECK(!seek(10));
      CHECK(next() == 20);
      CHECK(!seek(10));
      CHECK(!seek(20));
      CHECK(seek(20, false));
      CHECK(next() == 30);
      CHECK(seek(60));
      CHECK(!seek(50));
      CHECK(seek(60));
      CHECK(next() == 60);
      CHECK(!seek(50));
      CHECK(next() == 70);
      CHECK(seek(95));
      CHECK(next() == 0);
      CHECK(!seek(20));
      CHECK(!seek(99));
      CHECK(next() == 0);
      if (tree) {
        sm2::bound_t again = bound(20, true);
        REQUIRE(sm2::idx_scan_rebound(scan, &again, nullptr) == 0);
        CHECK(seek(30));
        CHECK(next() == 30);
      }
      sm2::idx_scanend(scan);
      REQUIRE(sm1::commit(s) == 0);
      sm2::idx_close(ix);
    }
  }
}

TEST_CASE("a seek of an LSM index's cursor that is closed says so") {
  // Verify every seek of a closed cursor fails with SM_ERR_SCANCLOSED: one
  // that would leave it in place, one back, and one at its end too
  // (../../../ISSUE.md, 1.133).
  // 1. Insert two texts of 9,000 bytes that differ in the last, so that
  //    their keys are cut to the same bytes, and "c". Commit.
  // 2. Set a savepoint, open two cursors, read one entry of the first, and
  //    the second to its end.
  // 3. Close them by a rollback to the savepoint, and then, in another
  //    transaction, by its commit.
  // 4. Seek the first to the second long text, to "c" and back to "a", and
  //    the second to "c": each fails so, as the next read does.
  db_t db;
  sm1::session_t *s = db.open();
  const std::vector<sm2::key_column_t> cols = {
      {&sm2::type_text, -1, nullptr, false, false}};
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  sm2::index_t *ix = open_kind(db, s, cols, false, 1, false);
  bool nn[1] = {false};
  const std::string texts[] = {sm2::make_varlena(std::string(8999, 'b') + '1'),
                               sm2::make_varlena(std::string(8999, 'b') + '2'),
                               sm2::make_varlena("c"), sm2::make_varlena("a")};
  for (size_t i = 0; i < 3; i++) {
    sm2::datum_t d[1] = {sm2::datum_from_ptr(texts[i].data())};
    REQUIRE(sm2::idx_insert(ix, d, nn, sm2::id_key(i + 1), {}, {}) == 0);
  }
  REQUIRE(sm1::commit(s) == 0);
  for (bool by_rollback : {true, false}) {
    CAPTURE(by_rollback);
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
    int mark = sm1::savepoint(s);
    REQUIRE(mark > 0);
    sm2::index_scan_t *first = nullptr;
    sm2::index_scan_t *ended = nullptr;
    REQUIRE(sm2::idx_scan(ix, nullptr, nullptr, first) == 0);
    REQUIRE(sm2::idx_scan(ix, nullptr, nullptr, ended) == 0);
    uint64_t id;
    bool cut;
    std::string_view value;
    REQUIRE(sm2::idx_scannxt(first, id, cut, value) == 0);
    CHECK(id == 1);
    for (int i = 0; i < 4; i++) {
      REQUIRE(sm2::idx_scannxt(ended, id, cut, value) == (i < 3 ? 0 : 1));
    }
    REQUIRE((by_rollback ? sm1::rollback(s, mark) : sm1::commit(s)) == 0);
    auto closed = [&](sm2::index_scan_t *scan, const std::string &to) {
      sm2::datum_t at[1] = {sm2::datum_from_ptr(to.data())};
      bool widened = false;
      sm1::reseterr();
      CHECK(sm2::idx_scan_seek(scan, sm2::bound_t{at, nn, true}, &widened) ==
            -1);
      CHECK(!widened);
      CHECK_MESSAGE(sm1::errnum() == sm1::SM_ERR_SCANCLOSED, sm1::errmsg());
    };
    closed(first, texts[1]);
    closed(first, texts[2]);
    closed(first, texts[3]);
    closed(ended, texts[2]);
    CHECK(sm2::idx_scannxt(first, id, cut, value) == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_SCANCLOSED);
    sm2::idx_scanend(first);
    sm2::idx_scanend(ended);
    if (by_rollback) {
      REQUIRE(sm1::commit(s) == 0);
    }
  }
  sm2::idx_close(ix);
}

TEST_CASE("an index cursor's seek says when its bound was cut") {
  // Verify a seek to a text too long for a key sets widened, and skips
  // no entry at or after it, in both kinds of index.
  // 1. Insert "a", and three texts of 9,000 bytes that differ in the last,
  //    so that their keys are cut to the same bytes.
  // 2. Read "a". A seek to the second long text sets widened, and gives
  //    the first too, as the cut bound is before all three.
  // 3. With the first read, a seek to the third sets widened and leaves
  //    the cursor where it is: the second and the third come.
  // 4. With a cursor that has read the first and sought "c", a seek to the
  //    third is a move back, and fails. It reads "c".
  db_t db;
  sm1::session_t *s = db.open();
  const std::vector<sm2::key_column_t> cols = {
      {&sm2::type_text, -1, nullptr, false, false}};
  uint16_t relid = 1;
  for (bool tree : {false, true}) {
    CAPTURE(tree);
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
    sm2::index_t *ix = open_kind(db, s, cols, false, relid++, tree);
    bool nn[1] = {false};
    std::vector<std::string> texts = {sm2::make_varlena("a")};
    for (char c : {'1', '2', '3'}) {
      texts.push_back(sm2::make_varlena(std::string(8999, 'b') + c));
    }
    texts.push_back(sm2::make_varlena("c"));
    for (size_t i = 0; i < texts.size(); i++) {
      sm2::datum_t d[1] = {sm2::datum_from_ptr(texts[i].data())};
      REQUIRE(sm2::idx_insert(ix, d, nn, sm2::id_key(i + 1), {}, {}) == 0);
    }
    sm2::index_scan_t *scan = nullptr;
    REQUIRE(sm2::idx_scan(ix, nullptr, nullptr, scan) == 0);
    uint64_t id;
    bool cut;
    std::string_view value;
    REQUIRE(sm2::idx_scannxt(scan, id, cut, value) == 0);
    CHECK(id == 1);
    bool widened = false;
    sm2::datum_t at[1] = {sm2::datum_from_ptr(texts[2].data())};
    REQUIRE(sm2::idx_scan_seek(scan, sm2::bound_t{at, nn, true}, &widened) ==
            0);
    CHECK(widened);
    REQUIRE(sm2::idx_scannxt(scan, id, cut, value) == 0);
    CHECK(id == 2);
    CHECK(cut);
    widened = false;
    at[0] = sm2::datum_from_ptr(texts[3].data());
    REQUIRE_MESSAGE(
        sm2::idx_scan_seek(scan, sm2::bound_t{at, nn, true}, &widened) == 0,
        sm1::errmsg());
    CHECK(widened);
    REQUIRE(sm2::idx_scannxt(scan, id, cut, value) == 0);
    CHECK(id == 3);
    REQUIRE(sm2::idx_scannxt(scan, id, cut, value) == 0);
    CHECK(id == 4);
    sm2::idx_scanend(scan);
    REQUIRE(sm2::idx_scan(ix, nullptr, nullptr, scan) == 0);
    REQUIRE(sm2::idx_scannxt(scan, id, cut, value) == 0);
    REQUIRE(sm2::idx_scannxt(scan, id, cut, value) == 0);
    CHECK(id == 2);
    at[0] = sm2::datum_from_ptr(texts[4].data());
    REQUIRE(sm2::idx_scan_seek(scan, sm2::bound_t{at, nn, true}, &widened) ==
            0);
    CHECK(!widened);
    at[0] = sm2::datum_from_ptr(texts[3].data());
    CHECK(sm2::idx_scan_seek(scan, sm2::bound_t{at, nn, true}) == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
    REQUIRE(sm2::idx_scannxt(scan, id, cut, value) == 0);
    CHECK(id == 5);
    sm2::idx_scanend(scan);
    REQUIRE(sm1::commit(s) == 0);
    sm2::idx_close(ix);
  }
}

TEST_CASE("tree index: an entry stays, outside the transaction") {
  // Verify what a tree does apart from sm1's entries.
  // 1. Insert an entry in a transaction and abort it: the entry is
  //    still there, as no transaction's.
  // 2. Insert it again: no change, no error. Delete it: still there.
  // 3. The entry's key, from the scan, is the one idx_entry_key makes
  //    of the same columns and row; its value's INCLUDE is null, its
  //    row's key the row's.
  // 4. A unique tree takes a key with a null by idx_insert, and
  //    refuses one without; idx_find refuses a tree.
  db_t db;
  sm1::session_t *s = db.open();
  std::vector<sm2::key_column_t> cols = {
      {&sm2::type_int4, -1, nullptr, false, false}};
  std::vector<sm2::attribute_t> include = {
      {&sm2::type_int4, -1, false, std::nullopt}};
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  sm2::index_t *ix = nullptr;
  REQUIRE(sm2::idx_open(s, db.store(), 3, cols, false, include, false, ix,
                        true) == 0);
  REQUIRE(sm2::idx_create(ix) == 0);
  CHECK(sm2::idx_is_tree(ix));
  REQUIRE(sm1::commit(s) == 0);

  sm2::datum_t d[1] = {sm2::datum_from_int32(7)};
  sm2::datum_t inc[1] = {sm2::datum_from_int32(70)};
  bool nn[1] = {false};
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm2::idx_insert(ix, d, nn, row_of(5), inc, nn) == 0);
  REQUIRE(sm1::abort(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(std::vector<uint64_t>{5} == ids_of(ix, nullptr, nullptr));
  REQUIRE(sm2::idx_insert(ix, d, nn, row_of(5), inc, nn) == 0);
  REQUIRE(sm2::idx_delete(ix, d, nn, row_of(5)) == 0);
  CHECK(std::vector<uint64_t>{5} == ids_of(ix, nullptr, nullptr));

  sm2::index_scan_t *scan = nullptr;
  REQUIRE(sm2::idx_scan(ix, nullptr, nullptr, scan) == 0);
  uint64_t id;
  bool cut;
  std::string_view value;
  REQUIRE(0 == sm2::idx_scannxt(scan, id, cut, value));
  std::string want;
  REQUIRE(sm2::idx_entry_key(ix, d, nn, row_of(5), want) == 0);
  CHECK(want == sm2::idx_scan_entry_key(scan));
  CHECK(row_of(5) == sm2::idx_scan_row(scan));
  CHECK_FALSE(cut);
  sm2::datum_t got;
  bool got_null = false;
  sm2::tup_desc_t desc(sm2::idx_value_schema(ix));
  REQUIRE(sm2::tup_decode(desc, value, 1, got, got_null) == 0);
  CHECK(got_null);
  sm2::idx_scanend(scan);
  REQUIRE(sm1::commit(s) == 0);
  sm2::idx_close(ix);

  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  sm2::index_t *u = open_kind(db, s, cols, true, 4, true);
  bool null1[1] = {true};
  CHECK(sm2::idx_insert(u, d, null1, row_of(1), {}, {}) == 0);
  CHECK(sm2::idx_insert(u, d, nn, row_of(2), {}, {}) == -1);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  std::string row;
  CHECK(sm2::idx_find(u, d, nn, id, &row) == -1);
  REQUIRE(sm1::commit(s) == 0);
  sm2::idx_close(u);
}

TEST_CASE("tree index: a dropped tree leaves the rest of its store") {
  // Verify idx_drop_tree (ISSUE.md 8.2).
  // 1. Commit 3,000 rows, each with an entry in three trees and in an index
  //    of sm1's entries, all in one store. The relid of the tree to drop is
  //    between two others.
  // 2. Ask for its drop at a commit, as sm3 does, and abort: it stays.
  // 3. Ask again, and commit: its pages are gone, so a scan of it finds no
  //    root.
  // 4. The other trees, the other index and the rows give what they gave.
  // 5. A drop of a tree that is not there is no error.
  // 6. A tree made under the relid is empty, and takes an entry.
  db_t db;
  sm1::session_t *s = db.open();
  std::vector<sm2::key_column_t> cols = {
      {&sm2::type_int4, -1, nullptr, false, false}};
  std::vector<sm2::attribute_t> schema = {
      {&sm2::type_int4, -1, false, std::nullopt}};
  sm2::rel_t *rel = nullptr;
  REQUIRE(sm2::rel_open(s, db.store(), 0, schema, {}, "rowno", "", rel) == 0);
  // 1.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  sm2::index_t *low = open_kind(db, s, cols, false, 1, true);
  sm2::index_t *gone = open_kind(db, s, cols, false, 2, true);
  sm2::index_t *high = open_kind(db, s, cols, false, 3, true);
  sm2::index_t *lsm = open_kind(db, s, cols, false, 4, false);
  std::vector<uint64_t> ids;
  bool nn[1] = {false};
  for (int32_t v = 0; v < 3000; v++) {
    sm2::datum_t d[1] = {sm2::datum_from_int32(v)};
    uint64_t id;
    REQUIRE(sm2::rel_insert(rel, d, nn, id) == 0);
    ids.push_back(id);
    for (sm2::index_t *ix : {low, gone, high, lsm}) {
      REQUIRE(sm2::idx_insert(ix, d, nn, row_of(id), {}, {}) == 0);
    }
  }
  REQUIRE(sm1::commit(s) == 0);
  // 2. and 3.
  const uint64_t store = db.store();
  auto ask = [&] {
    REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm1::on_commit(s, [s, store] {
              CHECK(0 == sm2::idx_drop_tree(s, store, 2));
            }) == 0);
  };
  ask();
  REQUIRE(sm1::abort(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  CHECK(ids == ids_of(gone, nullptr, nullptr));
  REQUIRE(sm1::commit(s) == 0);
  ask();
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  sm2::index_scan_t *scan = nullptr;
  uint64_t id;
  bool cut;
  std::string_view value;
  int rc = sm2::idx_scan(gone, nullptr, nullptr, scan);
  if (0 == rc) {
    rc = sm2::idx_scannxt(scan, id, cut, value);
    sm2::idx_scanend(scan);
  }
  CHECK(-1 == rc);
  CHECK(sm1::SM_ERR_CORRUPT == sm1::errnum());
  // 4.
  for (sm2::index_t *ix : {low, high, lsm}) {
    CHECK(ids == ids_of(ix, nullptr, nullptr));
  }
  sm2::rel_scan_t *rows = nullptr;
  REQUIRE(sm2::rel_scan(rel, 0, UINT64_MAX, rows) == 0);
  std::vector<uint64_t> seen;
  while (0 == sm2::rel_scannxt(rows, id, value)) {
    seen.push_back(id);
  }
  sm2::rel_scanend(rows);
  CHECK(ids == seen);
  REQUIRE(sm1::commit(s) == 0);
  // 5.
  ask();
  REQUIRE(sm1::commit(s) == 0);
  // 6.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm2::idx_create(gone) == 0);
  CHECK(ids_of(gone, nullptr, nullptr).empty());
  sm2::datum_t d[1] = {sm2::datum_from_int32(7)};
  REQUIRE(sm2::idx_insert(gone, d, nn, row_of(5), {}, {}) == 0);
  CHECK(std::vector<uint64_t>{5} == ids_of(gone, nullptr, nullptr));
  REQUIRE(sm1::commit(s) == 0);
  for (sm2::index_t *ix : {low, gone, high, lsm}) {
    sm2::idx_close(ix);
  }
  sm2::rel_close(rel);
}
