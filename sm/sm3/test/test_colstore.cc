/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_colstore.cc -- column store tables (../COLSTORE.md): their
 * kind in the catalog, what they refuse, and their data.
 */

#include "../src/catalog/internal.h"
#include "../src/colstore/colstore.h"
#include "analyze.h"
#include "db.h"
#include "doctest.h"
#include "sm3.h"
#include "sm_sys.h"
#include "ty_vec.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

/* Column c's int4 value of a row a stats key stores; null fails. */
int32_t stored_int4(std::string_view row, size_t c) {
  sm3::rg_row_cursor_t cur{row};
  std::string_view b;
  bool null = false, absent = false;
  for (size_t k = 0; k <= c; k++) {
    REQUIRE(sm3::rg_row_next(cur, b, null, absent) == 0);
  }
  REQUIRE(!null);
  REQUIRE(!absent);
  REQUIRE(b.size() == 4);
  return sm2::datum_to_int32(sm3::to_datum(&sm2::type_int4, b));
}

/*
 * A version of a row group, as the tests name one: (rg_id, ver). + n
 * is the version n past it, of the same row group.
 */
struct rgv_t {
  uint64_t rg_id = 0;
  uint32_t ver = 0;

  rgv_t operator+(uint32_t n) const { return {rg_id, ver + n}; }
  auto operator<=>(const rgv_t &) const = default;
};

/* The version a place names. */
rgv_t rgv(const sm3::place_t &p) { return {p.rg_id, p.ver}; }

/*
 * A catalog on a fresh database, loaded, with a session ss over s; its
 * row groups of rg_rows rows, if not 0 (sm3::cat_set_rg_rows), and of
 * sm3::rg_max_rows otherwise; of a release build's bytes, in either
 * build; with toast, its long datums out of line (sm3::cat_set_toast).
 */
class col_db_t : public db_t {
public:
  /* Initialize the catalog of "db", load it, and open a session. */
  explicit col_db_t(uint32_t rows = 0, bool toast = false)
      : rg_rows(rows), toast(toast) {
    s = open();
    REQUIRE(sm3::cat_init(env(), "db") == 0);
    load();
  }

  /* Stop the sealer, if a check that failed left it; then close. */
  ~col_db_t() {
    sm3::sealer_detach(cat);
    sm3::session_close(ss);
    sm3::cat_close(cat);
  }

  /* Restart, then load the catalog and open a session again. */
  sm3::catalog_t *reload() {
    sm3::session_close(ss);
    ss = nullptr;
    sm3::cat_close(cat);
    cat = nullptr;
    restart();
    s = open();
    load();
    return cat;
  }

  /* Begin a transaction on ss at level. */
  void begin(sm1::xctlevel_t level = sm1::xctlevel_t::read_committed) {
    REQUIRE(sm3::begin(ss, level) == 0);
  }

  /* Commit ss's transaction. */
  void commit() { REQUIRE_MESSAGE(sm3::commit(ss) == 0, sm1::errmsg()); }

  sm1::session_t *s = nullptr;
  sm3::session_t *ss = nullptr;
  sm3::catalog_t *cat = nullptr;
  const uint32_t rg_rows;
  const bool toast;

private:
  /* Load the catalog, with its row group size; open ss over s. */
  void load() {
    REQUIRE_MESSAGE(sm3::cat_open(env(), "db", cat) == 0, sm1::errmsg());
    // A debug build's limits are smaller (BUILDING.md); these tests
    // count rows by the build's most, and bytes by a release build's.
    REQUIRE(sm3::cat_set_rg_rows(cat, rg_rows ? rg_rows : sm3::rg_max_rows) ==
            0);
    REQUIRE(sm3::cat_set_rg_bytes(cat, sm3::rg_max_bytes) == 0);
    REQUIRE(sm3::cat_set_rg_total_bytes(cat, sm3::rg_max_total_bytes) == 0);
    if (toast) {
      REQUIRE(sm3::cat_set_toast(cat, true) == 0);
    }
    REQUIRE(sm3::session_open(cat, s, ss) == 0);
  }
};

/*
 * The rows of a row group of col_db_t's default: a release build's
 * 10,000, or a debug build's 1,024. The tests count by it, and their
 * comments call it R.
 */
constexpr int rg_n = int(sm3::rg_max_rows);

/*
 * The rows a = 0 .. cut1 - 1 are a fifth of R; then to cut2, a fifth
 * of the rest; then to cut3, a fifth of what is left: the deletes
 * before three compactions. A release build's are 2,000, 3,600 and
 * 4,880.
 */
constexpr int cut1 = rg_n / 5;
constexpr int cut2 = cut1 + (rg_n - cut1) / 5;
constexpr int cut3 = cut2 + (rg_n - cut2) / 5;

/* Make the table name (a int4, b text) in public; its oid. */
uint64_t make(col_db_t &db, const char *name, bool column_store) {
  std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"b", sm2::type_text.code, -1, false}};
  uint64_t oid = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, name, cols, oid,
                            {.column_store = column_store}) == 0);
  return oid;
}

/* The next batch of a scan that reads the one column attnum. */
int next_vec(sm3::scan_t *scan, int32_t attnum, uint32_t max_delta,
             ty_chunk_vec_t &vec, std::shared_ptr<const void> &owner,
             std::vector<uint8_t> &deleted) {
  return sm3::tbl_vec_batch_next(scan, std::span<const int32_t>(&attnum, 1),
                                 max_delta, &vec, &owner, deleted);
}

} // namespace

// Verify a table's kind is recorded, and lasts a restart.
// 1. Make a column store table c and a row store table r.
// 2. After a restart, c is a column store table, r is not, and c's
//    row group sequence gives ids.
TEST_CASE("a column store table keeps its kind across a restart") {
  col_db_t db;
  // 1. The tables.
  db.begin();
  uint64_t c = make(db, "c", true);
  uint64_t r = make(db, "r", false);
  db.commit();
  // 2. After a restart.
  sm3::catalog_t *cat = db.reload();
  auto dc = sm3::cat_get_table(cat, c);
  auto dr = sm3::cat_get_table(cat, r);
  REQUIRE(dc != nullptr);
  REQUIRE(dr != nullptr);
  CHECK(dc->column_store);
  CHECK(dc->rec.column_store);
  CHECK_FALSE(dr->column_store);
  REQUIRE(sm1::begin(db.s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t id = 0;
  CHECK(sm1::nextseq(db.s, "sm3.rg." + std::to_string(c), id) == 0);
  CHECK(id == 1);
  CHECK(sm1::nextseq(db.s, "sm3.rg." + std::to_string(r), id) == -1);
  REQUIRE(sm1::commit(db.s) == 0);
}

// Verify a column store table refuses an index, and a row store one
// does not.
// 1. An index on c fails with SM_ERR_INVALID.
// 2. An index on r is made.
TEST_CASE("a column store table refuses an index") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  uint64_t r = make(db, "r", false);
  std::vector<sm3::index_key_spec_t> keys = {{0, false, false, std::nullopt}};
  uint64_t ix = 0;
  // 1. Refused.
  CHECK(sm3::create_index(db.ss, c, "c_a", keys, ix) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  // 2. Made.
  CHECK_MESSAGE(sm3::create_index(db.ss, r, "r_a", keys, ix) == 0,
                sm1::errmsg());
  db.commit();
}

// Verify a SERIALIZABLE transaction cannot open a column store table,
// and the other levels can.
// 1. At READ COMMITTED and REPEATABLE READ, c opens.
// 2. At SERIALIZABLE, c's open fails with SM_ERR_UNSUPPORTED; r
//    opens.
TEST_CASE("a SERIALIZABLE transaction cannot use a column store table") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  uint64_t r = make(db, "r", false);
  db.commit();
  sm3::table_t *t = nullptr;
  // 1. The other levels.
  for (sm1::xctlevel_t level :
       {sm1::xctlevel_t::read_committed, sm1::xctlevel_t::repeatable_read}) {
    db.begin(level);
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    sm3::tbl_close(t);
    db.commit();
  }
  // 2. SERIALIZABLE.
  db.begin(sm1::xctlevel_t::serializable);
  CHECK(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_UNSUPPORTED);
  REQUIRE(sm3::tbl_open(db.ss, r, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::tbl_close(t);
  db.commit();
}

// Verify a dropped column store table takes its row group sequence.
// 1. Make c, and drop it.
// 2. Its row group sequence is gone.
TEST_CASE("a dropped column store table takes its sequence") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. Drop it.
  db.begin();
  REQUIRE(sm3::drop_table(db.ss, c) == 0);
  db.commit();
  // 2. The sequence is gone.
  REQUIRE(sm1::begin(db.s, sm1::xctlevel_t::read_committed) == 0);
  uint64_t id = 0;
  CHECK(sm1::nextseq(db.s, "sm3.rg." + std::to_string(c), id) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  REQUIRE(sm1::abort(db.s) == 0);
}

namespace {

/* Load n rows (a = i, b = "n" + i % 7) into c, in one transaction. */
void load_rows(col_db_t &db, uint64_t c, int n, bool commit = true) {
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE_MESSAGE(sm3::tbl_load_open(t, l) == 0, sm1::errmsg());
  for (int i = 0; i < n; i++) {
    std::string b = sm2::make_varlena("n" + std::to_string(i % 7));
    sm2::datum_t d[2] = {sm2::datum_from_int32(i),
                         reinterpret_cast<sm2::datum_t>(b.data())};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_load_add(l, d, null, id) == 0, sm1::errmsg());
  }
  REQUIRE_MESSAGE(sm3::tbl_load_close(l) == 0, std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  if (commit) {
    db.commit();
  } else {
    REQUIRE(sm3::abort(db.ss) == 0);
  }
}

/* What a scan of c gives: the a of each row, and its b, or "-". */
std::map<int32_t, std::string> scan_rows(col_db_t &db, uint64_t c,
                                         std::vector<uint8_t> cols = {},
                                         std::vector<sm3::col_bound_t> b = {}) {
  std::map<int32_t, std::string> out;
  db.begin(sm1::xctlevel_t::repeatable_read);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE_MESSAGE(sm3::tbl_scan_columns(t, cols, b, 0, UINT64_MAX, scan) == 0,
                  sm1::errmsg());
  uint64_t id;
  std::string_view tuple;
  const sm3::table_def_t &def = sm3::tbl_def(t);
  int rc;
  while ((rc = sm3::tbl_scannxt(scan, id, tuple)) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(def.desc, tuple, d, null) == 0);
    int32_t a = null[0] ? -1 : sm2::datum_to_int32(d[0]);
    std::string v = "-";
    if (!null[1]) {
      std::string_view bytes;
      REQUIRE(sm2::datum_bytes(&sm2::type_text, -1, d[1], bytes) == 0);
      v = std::string(sm2::varlena_payload(bytes));
    }
    CHECK(out.count(a) == 0);
    out[a] = v;
  }
  CHECK(rc == 1);
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  return out;
}

/* The row groups of c's store its transaction sees. */
size_t row_groups(col_db_t &db, uint64_t c) {
  db.begin();
  std::shared_ptr<const sm3::table_def_t> def = sm3::cat_get_table(db.cat, c);
  std::vector<sm1::fileset_t> sets;
  REQUIRE(sm1::fileset_list(db.s, def->storeid, sets) == 0);
  db.commit();
  return sets.size();
}

} // namespace

// Verify a bulk load writes whole row groups, the rest to the delta
// store, and a scan reads every row once, before and after a restart.
// 1. Load 2R + R/2 rows into c: two row groups, R/2 rows in the delta.
// 2. A scan gives each row once, with its values.
// 3. After a restart, the same.
TEST_CASE("a bulk load writes row groups, and a scan reads every row") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The load.
  const int n = 2 * rg_n + rg_n / 2;
  load_rows(db, c, n);
  CHECK(row_groups(db, c) == 2);
  // 2. Every row, once.
  auto rows = scan_rows(db, c);
  REQUIRE(rows.size() == size_t(n));
  CHECK(rows[0] == "n0");
  const int mid = rg_n + rg_n / 4;
  CHECK(rows[mid] == "n" + std::to_string(mid % 7));
  CHECK(rows[n - 1] == "n" + std::to_string((n - 1) % 7));
  // 3. After a restart.
  db.reload();
  CHECK(scan_rows(db, c).size() == size_t(n));
}

// Verify a scan's bounds skip row groups, and its columns are those
// read.
// 1. Load 2R + R/2 rows, a ascending: row group 1 holds a 0..R-1,
//    row group 2 a R..2R-1.
// 2. With a = R + R/2, row group 1 is skipped: the scan gives row
//    group 2's rows and the delta store's, R + R/2.
// 3. With a > 3R, both are skipped: the delta's R/2 alone.
// 4. Reading a alone, b is null in the row groups' rows.
TEST_CASE("a scan's bounds skip row groups that cannot match") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, 2 * rg_n + rg_n / 2);
  auto key = [](int32_t v) {
    std::string k, d(4, '\0');
    memcpy(d.data(), &v, 4);
    REQUIRE(sm2::type_int4.key_encode(d, -1, nullptr, k) == 0);
    return k;
  };
  // 2. An equality.
  sm3::col_bound_t eq{0, {}};
  eq.bound.has_lo = eq.bound.has_hi = true;
  eq.bound.lo = eq.bound.hi = key(rg_n + rg_n / 2);
  CHECK(scan_rows(db, c, {}, {eq}).size() == size_t(rg_n + rg_n / 2));
  // 3. A range past every row group.
  sm3::col_bound_t gt{0, {}};
  gt.bound.has_lo = true;
  gt.bound.lo_incl = false;
  gt.bound.lo = key(3 * rg_n);
  CHECK(scan_rows(db, c, {}, {gt}).size() == size_t(rg_n / 2));
  // 4. One column read.
  auto rows = scan_rows(db, c, {true, false});
  REQUIRE(rows.size() == size_t(2 * rg_n + rg_n / 2));
  CHECK(rows[5] == "-");
  const int in_delta = 2 * rg_n + rg_n / 4;
  CHECK(rows[in_delta] == "n" + std::to_string(in_delta % 7));
}

// Verify an aborted bulk load leaves no row group and no row.
// 1. Load R + R/5 rows, and abort.
// 2. No row group is seen, and a scan gives no row.
TEST_CASE("an aborted bulk load leaves no row group") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The aborted load.
  load_rows(db, c, rg_n + rg_n / 5, false);
  // 2. Nothing.
  CHECK(row_groups(db, c) == 0);
  CHECK(scan_rows(db, c).empty());
}

namespace {

/* Where row a is: (place, _id), read by a scan of c. */
std::pair<sm3::place_t, uint64_t> where(col_db_t &db, uint64_t c, int32_t a) {
  std::pair<sm3::place_t, uint64_t> at{{UINT64_MAX, 0, 0}, 0};
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
    if (!null[0] && sm2::datum_to_int32(d[0]) == a) {
      at = {sm3::tbl_scan_place(scan), id};
    }
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  return at;
}

/* The row (a, b) as datums, b's varlena in buf. */
struct row_t {
  row_t(int32_t a, const std::string &b) : buf(sm2::make_varlena(b)) {
    d[0] = sm2::datum_from_int32(a);
    d[1] = reinterpret_cast<sm2::datum_t>(buf.data());
  }
  std::string buf;
  sm2::datum_t d[2];
  bool null[2] = {false, false};
};

} // namespace

// Verify a row of a row group is deleted and updated by its name.
// 1. Load R + R/2 rows: a = 7 and a = 8 in the row group, a = R + R/5
//    in the delta store.
// 2. Delete a = 7 at (rg_id, _id): a scan no longer gives it; a
//    second delete fails with SM_ERR_NOTFOUND.
// 3. Update a = 8 to b = "x": a scan gives it once, from the delta
//    store, under its _id.
// 4. Delete a = R + R/5 in the delta store, at (0, _id).
TEST_CASE("a row of a row group is deleted and updated") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  const int n = rg_n + rg_n / 2, in_delta = rg_n + rg_n / 5;
  load_rows(db, c, n);
  auto [rg7, id7] = where(db, c, 7);
  auto [rg8, id8] = where(db, c, 8);
  auto [rg12, id12] = where(db, c, in_delta);
  CHECK(rg7.rg_id != 0);
  CHECK(rgv(rg8) == rgv(rg7));
  CHECK(rg12.rg_id == 0);
  // 2. Delete a = 7.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t, rg7, id7) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(n - 1));
  CHECK(rows.count(7) == 0);
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  CHECK(sm3::tbl_delete_at(t, rg7, id7) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  sm3::tbl_close(t);
  REQUIRE(sm3::abort(db.ss) == 0);
  // 3. Update a = 8.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r8(8, "x");
  REQUIRE_MESSAGE(sm3::tbl_update_at(t, rg8, id8, r8.d, r8.null) == 0,
                  sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(n - 1));
  CHECK(rows[8] == "x");
  auto [rg8b, id8b] = where(db, c, 8);
  CHECK(rg8b.rg_id == 0);
  CHECK(id8b == id8);
  // 4. Delete in the delta store.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::tbl_delete_at(t, {}, id12) == 0);
  sm3::tbl_close(t);
  db.commit();
  CHECK(scan_rows(db, c).count(in_delta) == 0);
}

// Verify concurrent writers of a row of a row group, by level.
// 1. R (REPEATABLE READ) begins; S deletes a = 9 and commits; R's
//    delete of it fails with SM_ERR_CONFLICT.
// 2. S updates a = 10 into the delta store, and commits; C (READ
//    COMMITTED, its statement's snapshot older) deletes it at its
//    row group's name: SM_ERR_UPDATED, then at (0, _id): done.
// 3. An aborted delete leaves the row.
TEST_CASE("concurrent writers of a row of a row group") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  load_rows(db, c, rg_n + rg_n / 5);
  auto [rg9, id9] = where(db, c, 9);
  auto [rg10, id10] = where(db, c, 10);
  auto [rg11, id11] = where(db, c, 11);
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  sm3::table_t *t = nullptr, *t2 = nullptr;
  // 1. R, then S's delete.
  db.begin(sm1::xctlevel_t::repeatable_read);
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  REQUIRE(sm3::tbl_delete_at(t2, rg9, id9) == 0);
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  CHECK(sm3::tbl_delete_at(t, rg9, id9) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  sm3::tbl_close(t);
  sm3::abort(db.ss);
  // 2. S's update, then C's delete.
  db.begin(sm1::xctlevel_t::read_committed);
  REQUIRE(sm1::stmt_begin(db.s) == 0);
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  std::string_view tuple;
  // A read takes the statement's snapshot, before S commits.
  CHECK(sm3::tbl_read(t, id11, tuple) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  row_t r10(10, "y");
  REQUIRE(sm3::tbl_update_at(t2, rg10, id10, r10.d, r10.null) == 0);
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  CHECK(sm3::tbl_delete_at(t, rg10, id10) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_UPDATED);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t, {}, id10) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  CHECK(scan_rows(db, c).count(10) == 0);
  // 3. An aborted delete.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::tbl_delete_at(t, rg11, id11) == 0);
  sm3::tbl_close(t);
  REQUIRE(sm3::abort(db.ss) == 0);
  CHECK(scan_rows(db, c).count(11) == 1);
  sm3::session_close(ss2);
}

namespace {

/* Insert rows a = from .. to - 1 into c, one at a time, in one transaction. */
void insert_rows(col_db_t &db, uint64_t c, int from, int to,
                 std::function<void()> after_visible = nullptr) {
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int i = from; i < to; i++) {
    row_t r(i, "n" + std::to_string(i % 7));
    uint64_t id;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  // after_visible runs when the commit is visible, before sm3 counts it.
  if (after_visible) {
    REQUIRE(sm1::on_commit(db.ss->sm1, std::move(after_visible)) == 0);
  }
  db.commit();
}

/* Seal c once, in a transaction of its own; whether it sealed. */
bool seal(sm3::session_t *ss, uint64_t c) {
  bool sealed = false;
  REQUIRE_MESSAGE(sm3::tbl_seal(ss, c, sealed) == 0, sm1::errmsg());
  return sealed;
}

} // namespace

// Verify a scan gives each row's key, a row group's and a delta row's,
// as id_key(_id), however often it is asked.
// 1. Load R + R/5 rows, so a row group, and insert 10 delta rows.
// 2. Scan c; ask each row's key twice before the next row.
// 3. Each answer is id_key(_id), and both kinds of row were seen.
TEST_CASE("a scan gives a row group's row its key, as a delta row's") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. A row group, and rows in the delta store.
  load_rows(db, c, rg_n + rg_n / 5);
  insert_rows(db, c, 3 * rg_n, 3 * rg_n + 10);
  REQUIRE(row_groups(db, c) >= 1);
  // 2. Each row's key, twice.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  size_t in_rg = 0, in_delta = 0;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    CAPTURE(id);
    // 3. Each answer is id_key(_id).
    const std::string want = sm2::id_key(id);
    CHECK(sm3::tbl_scan_key(scan) == want);
    CHECK(sm3::tbl_scan_key(scan) == want);
    (0 == sm3::tbl_scan_place(scan).rg_id ? in_delta : in_rg)++;
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  CHECK(in_rg > 0);
  CHECK(in_delta > 0);
  CHECK(in_rg + in_delta == size_t(rg_n + rg_n / 5 + 10));
}

namespace {

/*
 * Make the table w of each kind of datum: int4, int8, float8, bool, a
 * uuid (by reference, fixed), and text, bytea and text (varlenas); its
 * oid.
 */
uint64_t make_kinds(col_db_t &db) {
  std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"b", sm2::type_int8.code, -1, false},
      {"c", sm2::type_float8.code, -1, false},
      {"d", sm2::type_bool.code, -1, false},
      {"e", sm2::type_uuid.code, -1, false},
      {"f", sm2::type_text.code, -1, false},
      {"g", sm2::type_bytea.code, -1, false},
      {"h", sm2::type_text.code, -1, false}};
  uint64_t oid = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "w", cols, oid,
                            {.column_store = true}) == 0);
  return oid;
}

/*
 * Row i of w: f past 126 bytes, a 4-byte header, every third row; h
 * past 2,048 bytes, annexed, every seventh; one column null every
 * fifth. Not copied: its datums point into its strings.
 */
struct kinds_row_t {
  static constexpr size_t n = 8;
  sm2::datum_t d[n];
  bool null[n] = {};
  std::string e, f, g, h;

  explicit kinds_row_t(int i)
      : e(16, static_cast<char>(i)),
        f(sm2::make_varlena(0 == i % 3 ? std::string(200 + i % 50, 'f')
                                       : "f" + std::to_string(i))),
        g(sm2::make_varlena(std::string(1 + i % 9, static_cast<char>(i)))),
        h(sm2::make_varlena(0 == i % 7 ? std::string(3000, 'h')
                                       : "h" + std::to_string(i % 11))) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_int64(int64_t{i} * -1000003);
    d[2] = sm2::datum_from_double(i / 3.0);
    d[3] = sm2::datum_from_bool(0 == i % 2);
    d[4] = sm2::datum_from_ptr(e.data());
    d[5] = sm2::datum_from_ptr(f.data());
    d[6] = sm2::datum_from_ptr(g.data());
    d[7] = sm2::datum_from_ptr(h.data());
    if (0 == i % 5) {
      null[1 + (i / 5) % 7] = true;
    }
  }
  kinds_row_t(const kinds_row_t &) = delete;
};

/* The bytes of datum d of column k of t, or nullopt if null. */
std::optional<std::string> datum_of(sm3::table_t *t, size_t k, sm2::datum_t d,
                                    bool null) {
  if (null) {
    return std::nullopt;
  }
  const sm2::attribute_t &a = sm3::tbl_def(t).desc.schema[k];
  std::string_view b;
  REQUIRE(sm2::datum_bytes(a.type, a.typmod, d, b) == 0);
  return std::string(b);
}

} // namespace

// Verify a row group's row read by ref alone, as datums, gives what
// its tuple gives, for each kind of datum (../COLSTORE.md §12.3).
// 1. Load R + R/5 rows of w, and insert 10 rows into the delta store.
// 2. Scan w for the bytes: each row's _id and tuple.
// 3. Scan w by ref alone: each row has the _id of the first scan, and
//    pin_tuple gives its tuple, before and after a deform.
// 4. pin_deform, whole and in two steps, and pin_decode of each
//    column give the bytes and nulls of the tuple's deform.
// 5. A deform past the schema fails with SM_ERR_INVALID.
// 6. Row group rows and delta rows were both read, and a row group's
//    annexed value: its datum is a pointer, as in the tuple.
TEST_CASE("a row group's row read by ref gives the datums of its tuple") {
  col_db_t db;
  db.begin();
  uint64_t w = make_kinds(db);
  db.commit();
  // 1. Row groups, and delta rows.
  const int n = rg_n + rg_n / 5;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < n; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_load_add(l, r.d, r.null, id) == 0, sm1::errmsg());
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  for (int i = n; i < n + 10; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(row_groups(db, w) >= 1);

  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IS, t) == 0);
  const size_t ncols = kinds_row_t::n;
  // 2. The bytes.
  std::vector<std::pair<uint64_t, std::string>> want;
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    want.emplace_back(id, std::string(tuple));
  }
  sm3::tbl_scanend(scan);
  REQUIRE(want.size() == size_t(n + 10));
  // 3. By ref alone.
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  sm3::pin_ref_t ref;
  size_t at = 0, in_rg = 0, in_delta = 0, annexed = 0;
  while (sm3::tbl_scannxt(scan, id, ref) == 0) {
    REQUIRE(at < want.size());
    CAPTURE(id);
    CHECK(id == want[at].first);
    const std::string &bytes = want[at].second;
    sm2::datum_t td[ncols], pd[ncols], sd[ncols];
    bool tn[ncols], pn[ncols], sn[ncols];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, bytes, td, tn) == 0);
    // 4. Whole, before the tuple is made; then in two steps after.
    REQUIRE(sm3::pin_deform(ref, 0, ncols, pd, pn) == 0);
    std::string_view pt;
    REQUIRE(sm3::pin_tuple(ref, pt) == 0);
    CHECK(pt == bytes);
    REQUIRE(sm3::pin_deform(ref, 0, 3, sd, sn) == 0);
    REQUIRE(sm3::pin_deform(ref, 3, ncols, sd, sn) == 0);
    for (size_t k = 0; k < ncols; k++) {
      CAPTURE(k);
      const auto expect = datum_of(t, k, td[k], tn[k]);
      CHECK(datum_of(t, k, pd[k], pn[k]) == expect);
      CHECK(datum_of(t, k, sd[k], sn[k]) == expect);
      sm2::datum_t v;
      bool vn;
      REQUIRE(sm3::pin_decode(ref, k, v, vn) == 0);
      CHECK(datum_of(t, k, v, vn) == expect);
    }
    // 5. Past the schema.
    sm2::datum_t over[ncols + 1];
    bool over_n[ncols + 1];
    CHECK(sm3::pin_deform(ref, 0, ncols + 1, over, over_n) == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
    const bool rg = 0 != sm3::tbl_scan_place(scan).rg_id;
    (rg ? in_rg : in_delta)++;
    const auto h = datum_of(t, 7, pd[7], pn[7]);
    annexed += rg && h && sm2::varlena_is_toast(*h);
    at++;
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  // 6. Both kinds of row.
  CHECK(at == want.size());
  CHECK(in_rg > 0);
  CHECK(in_delta > 0);
  CHECK(annexed > 0);
}

// Verify a borrowed column survives scan advance and close.
// 1. Load a row group plus ten delta rows.
// 2. Delete the first sealed row.
// 3. Retain the sealed vector and read the delta vector.
// 4. Close the cursor and verify the retained values and delete mask.
TEST_CASE("an int4 batch holds its column after scan close") {
  col_db_t db;
  db.begin();
  const uint64_t c = make(db, "batch", true);
  db.commit();
  load_rows(db, c, rg_n + 10);
  const auto [place, id] = where(db, c, 0);
  REQUIRE(place.rg_id != 0);
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::tbl_delete_at(t, place, id) == 0);
  sm3::tbl_close(t);
  db.commit();

  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_columns(t, {true, false}, {}, 0, UINT64_MAX, scan) ==
          0);
  ty_chunk_vec_t sealed{}, delta{};
  std::shared_ptr<const void> sealed_owner, delta_owner;
  std::vector<uint8_t> dead, delta_dead;
  REQUIRE(next_vec(scan, 0, 10, sealed, sealed_owner, dead) == 0);
  REQUIRE(next_vec(scan, 0, 10, delta, delta_owner, delta_dead) == 0);
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();

  REQUIRE(sealed.n == static_cast<uint32_t>(rg_n));
  REQUIRE(dead.size() == sealed.n);
  CHECK(dead[0]);
  CHECK_FALSE(dead[1]);
  CHECK(static_cast<const int32_t *>(
            sealed.values)[sealed.codes ? sealed.codes[1] : 1] == 1);
  REQUIRE(delta.n == 10);
  CHECK(delta_dead.empty());
  CHECK(static_cast<const int32_t *>(delta.values)[0] == rg_n);
}

// Verify a batch scan of several fixed-width columns gives each its values
// and nulls, in the scan's order, row for row, on row groups and on delta
// rows, and a deleted row's bit.
// 1. Load row groups and some delta rows of w; delete the first row.
// 2. Open a scan of d, b, a and c (bool, int8, int4, float8), in that order.
// 3. For each batch, each live row's four values are those the row was
//    made with, or null where it was made null.
// 4. Every row but the deleted one came once, and both kinds of batch came.
TEST_CASE("a batch scan of several columns keeps their rows together") {
  col_db_t db;
  db.begin();
  const uint64_t w = make_kinds(db);
  db.commit();
  // 1. The rows.
  const int n = rg_n + rg_n / 5;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < n; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_load_add(l, r.d, r.null, id) == 0, sm1::errmsg());
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  for (int i = n; i < n + 10; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  db.commit();
  const auto [place, id0] = where(db, w, 0);
  REQUIRE(place.rg_id != 0);
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::tbl_delete_at(t, place, id0) == 0);
  sm3::tbl_close(t);
  db.commit();

  // 2. The scan.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_columns(
              t, {true, true, true, true, false, false, false, false}, {}, 0,
              UINT64_MAX, scan) == 0);
  const int32_t cols[4] = {3, 1, 0, 2};
  std::vector<int> seen(n + 10, 0);
  size_t rg_batches = 0, delta_batches = 0;
  for (;;) {
    ty_chunk_vec_t vecs[4]{};
    std::shared_ptr<const void> owners[4];
    std::vector<uint8_t> dead;
    const int rc = sm3::tbl_vec_batch_next(scan, cols, 100, vecs, owners, dead);
    REQUIRE(rc >= 0);
    if (rc == 1)
      break;
    (vecs[0].n == static_cast<uint32_t>(rg_n) ||
             vecs[0].n == static_cast<uint32_t>(n - rg_n)
         ? rg_batches
         : delta_batches)++;
    for (int k = 1; k < 4; ++k)
      REQUIRE(vecs[k].n == vecs[0].n);
    // 3. Each live row.
    auto at = [&](int k, uint32_t r, auto &out) {
      const uint32_t slot = vecs[k].codes ? vecs[k].codes[r] : r;
      memcpy(&out,
             static_cast<const uint8_t *>(vecs[k].values) + slot * sizeof(out),
             sizeof(out));
    };
    auto is_null = [&](int k, uint32_t r) {
      return vecs[k].flags && (vecs[k].flags[r] & TY_VEC_NULL);
    };
    for (uint32_t r = 0; r < vecs[0].n; ++r) {
      if (!dead.empty() && dead[r])
        continue;
      REQUIRE_FALSE(is_null(2, r));
      int32_t a;
      at(2, r, a);
      REQUIRE((a >= 0 && a < n + 10));
      seen[a]++;
      // The null pattern of kinds_row_t: every fifth row, one column.
      const int nulled = 0 == a % 5 ? 1 + (a / 5) % 7 : -1;
      CHECK(is_null(1, r) == (1 == nulled));
      CHECK(is_null(3, r) == (2 == nulled));
      CHECK(is_null(0, r) == (3 == nulled));
      if (!is_null(1, r)) {
        int64_t b;
        at(1, r, b);
        CHECK(b == int64_t{a} * -1000003);
      }
      if (!is_null(3, r)) {
        double c;
        at(3, r, c);
        CHECK(c == a / 3.0);
      }
      if (!is_null(0, r)) {
        uint8_t d;
        at(0, r, d);
        CHECK(d == (0 == a % 2 ? 1 : 0));
      }
    }
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  // 4. Each row once, but the deleted one.
  CHECK(seen[0] == 0);
  for (int i = 1; i < n + 10; ++i)
    CHECK(seen[i] == 1);
  CHECK(rg_batches >= 1);
  CHECK(delta_batches >= 1);
}

// Verify a batch scan gives text columns as a pointer to a varlena for each
// row, on row groups and on delta rows, and a deleted row's bit.
// 1. Load row groups and some delta rows of w; delete the first row.
// 2. Open a scan of h and f (both text) and a (int4).
// 3. For each batch, each live row's two texts are what the row was made
//    with; a long one is an external pointer; a null row is flagged.
// 4. Every row but the deleted one came once.
TEST_CASE("a batch scan gives text columns as pointers to varlenas") {
  col_db_t db;
  db.begin();
  const uint64_t w = make_kinds(db);
  db.commit();
  // 1. The rows.
  const int n = rg_n + rg_n / 5;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < n; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_load_add(l, r.d, r.null, id) == 0, sm1::errmsg());
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  for (int i = n; i < n + 10; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  db.commit();
  const auto [place, id0] = where(db, w, 0);
  REQUIRE(place.rg_id != 0);
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::tbl_delete_at(t, place, id0) == 0);
  sm3::tbl_close(t);
  db.commit();

  // 2. The scan.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_columns(
              t, {true, false, false, false, false, true, false, true}, {}, 0,
              UINT64_MAX, scan) == 0);
  const int32_t cols[3] = {7, 5, 0};
  std::vector<int> seen(n + 10, 0);
  // The payload of the varlena at p: a 1-byte header or a 4-byte one.
  auto payload = [](const char *p) {
    if (static_cast<uint8_t>(p[0]) & 1)
      return std::string(p + 1, ((static_cast<uint8_t>(p[0]) >> 1) & 0x7f) - 1);
    uint32_t head;
    memcpy(&head, p, sizeof(head));
    return std::string(p + 4, (head >> 2) - 4);
  };
  for (;;) {
    ty_chunk_vec_t vecs[3]{};
    std::shared_ptr<const void> owners[3];
    std::vector<uint8_t> dead;
    const int rc = sm3::tbl_vec_batch_next(scan, cols, 100, vecs, owners, dead);
    REQUIRE(rc >= 0);
    if (rc == 1)
      break;
    // 3. Each live row.
    for (uint32_t r = 0; r < vecs[0].n; ++r) {
      if (!dead.empty() && dead[r])
        continue;
      const uint32_t slot = vecs[2].codes ? vecs[2].codes[r] : r;
      int32_t a;
      memcpy(&a, static_cast<const uint8_t *>(vecs[2].values) + slot * 4, 4);
      REQUIRE((a >= 0 && a < n + 10));
      seen[a]++;
      const int nulled = 0 == a % 5 ? 1 + (a / 5) % 7 : -1;
      auto text_at = [&](int k) {
        const uint32_t at = vecs[k].codes ? vecs[k].codes[r] : r;
        return payload(static_cast<const char *const *>(vecs[k].values)[at]);
      };
      const std::string want_f =
          0 == a % 3 ? std::string(200 + a % 50, 'f') : "f" + std::to_string(a);
      const std::string want_h =
          0 == a % 7 ? std::string(3000, 'h') : "h" + std::to_string(a % 11);
      const bool f_null = vecs[1].flags && (vecs[1].flags[r] & TY_VEC_NULL);
      const bool h_null = vecs[0].flags && (vecs[0].flags[r] & TY_VEC_NULL);
      CHECK(f_null == (5 == nulled));
      CHECK(h_null == (7 == nulled));
      // A null row's pointer still names a varlena, whose bytes mean nothing.
      if (!f_null)
        CHECK(want_f == text_at(1));
      if (!h_null) {
        const uint32_t at = vecs[0].codes ? vecs[0].codes[r] : r;
        const auto *q = static_cast<const char *const *>(vecs[0].values)[at];
        // A long value of a row group is out of line: an external pointer,
        // not its bytes. A delta row holds it in line.
        if (sm2::varlena_toast != q[0])
          CHECK(want_h == text_at(0));
        else
          CHECK(0 == a % 7);
      }
    }
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  // 4. Each row once, but the deleted one.
  CHECK(seen[0] == 0);
  for (int i = 1; i < n + 10; ++i)
    CHECK(seen[i] == 1);
}

// Verify a batch of delta rows marks a null in its first row.
// 1. Insert three rows of w into the delta store: the first has b null.
// 2. Scan b and a: b's first row is flagged null, and the others are not.
TEST_CASE("a batch of delta rows flags a null in its first row") {
  col_db_t db;
  db.begin();
  const uint64_t w = make_kinds(db);
  db.commit();
  // 1. The rows.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int i = 0; i < 3; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  db.commit();
  // 2. The scan.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_columns(
              t, {true, true, false, false, false, false, false, false}, {}, 0,
              UINT64_MAX, scan) == 0);
  const int32_t cols[2] = {1, 0};
  ty_chunk_vec_t vecs[2]{};
  std::shared_ptr<const void> owners[2];
  std::vector<uint8_t> dead;
  REQUIRE(sm3::tbl_vec_batch_next(scan, cols, 10, vecs, owners, dead) == 0);
  REQUIRE(vecs[0].n == 3);
  REQUIRE(vecs[0].flags != nullptr);
  CHECK((vecs[0].flags[0] & TY_VEC_NULL));
  CHECK_FALSE((vecs[0].flags[1] & TY_VEC_NULL));
  CHECK_FALSE((vecs[0].flags[2] & TY_VEC_NULL));
  CHECK(vecs[1].flags == nullptr);
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
}

// Verify a batch scan gives a column added after the seal, of any width, as
// its missing value, or as null, in each row of a row group.
// 1. Load a row group of c, then add z (int8, missing -7) and y (float8, no
//    missing value, null allowed).
// 2. Scan z and y: the row group's vectors hold -7 in each row of z, and
//    every row of y is null.
TEST_CASE("a batch scan gives a column added later as its missing value") {
  col_db_t db;
  db.begin();
  const uint64_t c = make(db, "added", true);
  db.commit();
  // 1. The row group, and the columns.
  load_rows(db, c, rg_n);
  REQUIRE(row_groups(db, c) == 1);
  const int64_t v = -7;
  const std::string missing(reinterpret_cast<const char *>(&v), sizeof(v));
  db.begin();
  REQUIRE_MESSAGE(sm3::add_column(db.ss, c,
                                  {"z", sm2::type_int8.code, -1, false},
                                  std::string_view(missing)) == 0,
                  sm1::errmsg());
  REQUIRE_MESSAGE(sm3::add_column(db.ss, c,
                                  {"y", sm2::type_float8.code, -1, false},
                                  std::nullopt) == 0,
                  sm1::errmsg());
  db.commit();
  // 2. The scan.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_columns(t, {false, false, true, true}, {}, 0,
                                UINT64_MAX, scan) == 0);
  const int32_t cols[2] = {2, 3};
  ty_chunk_vec_t vecs[2]{};
  std::shared_ptr<const void> owners[2];
  std::vector<uint8_t> dead;
  REQUIRE(sm3::tbl_vec_batch_next(scan, cols, 10, vecs, owners, dead) == 0);
  REQUIRE(vecs[0].n == static_cast<uint32_t>(rg_n));
  REQUIRE(vecs[1].n == static_cast<uint32_t>(rg_n));
  CHECK(vecs[0].flags == nullptr);
  REQUIRE(vecs[1].flags != nullptr);
  for (uint32_t r = 0; r < vecs[0].n; ++r) {
    int64_t z;
    memcpy(&z, static_cast<const uint8_t *>(vecs[0].values) + r * sizeof(z),
           sizeof(z));
    CHECK(z == -7);
    CHECK((vecs[1].flags[r] & TY_VEC_NULL));
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
}

// Verify a bounded int4 batch scan prunes row groups by their zonemaps
// and drops no row of a batch it does read.
// 1. Load a row group and ten delta rows; a is 0 .. rg_n + 9.
// 2. Read the batches under a bound that no sealed row meets: only the
//    delta rows come.
// 3. Read under a bound that all sealed rows meet: both come.
// 4. Read under a bound that part of a row group meets: the row group
//    comes whole, as the caller tests each row.
// 5. Read under a "not equal" bound: it prunes nothing.
TEST_CASE("a bounded int4 batch scan prunes row groups and no rows") {
  col_db_t db;
  db.begin();
  const uint64_t c = make(db, "pruned", true);
  db.commit();
  load_rows(db, c, rg_n + 10);

  // The batches of a scan of a under one predicate: those of a row group
  // (rg_n rows) and the delta rows.
  auto read = [&](sm3::col_op_t op, sm2::datum_t v) {
    sm3::col_filters_t filters(2);
    sm3::col_pred_t p;
    p.op = op;
    p.value = v;
    filters[0].push_back(std::move(p));
    std::pair<int, int> got{0, 0};
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    sm3::scan_t *scan = nullptr;
    REQUIRE_MESSAGE(sm3::tbl_scan_pruned(t, {true, false}, filters, 0,
                                         UINT64_MAX, scan) == 0,
                    sm1::errmsg());
    for (;;) {
      ty_chunk_vec_t vec{};
      std::shared_ptr<const void> owner;
      std::vector<uint8_t> dead;
      const int rc = next_vec(scan, 0, 100, vec, owner, dead);
      REQUIRE(rc >= 0);
      if (rc == 1)
        break;
      (vec.n == static_cast<uint32_t>(rg_n) ? got.first : got.second)++;
    }
    sm3::tbl_scanend(scan);
    sm3::tbl_close(t);
    db.commit();
    return got;
  };
  using op = sm3::col_op_t;
  // 2. a < 0: the row group's zonemap is 0 .. rg_n - 1.
  CHECK(read(op::lt, sm2::datum_from_int32(0)) == std::pair<int, int>{0, 1});
  CHECK(read(op::gt, sm2::datum_from_int32(rg_n + 100)) ==
        std::pair<int, int>{0, 1});
  // 3. a >= 0: nothing is pruned.
  CHECK(read(op::ge, sm2::datum_from_int32(0)) == std::pair<int, int>{1, 1});
  // 4. a < 5: some rows of the row group meet it, and it is read whole.
  CHECK(read(op::lt, sm2::datum_from_int32(5)) == std::pair<int, int>{1, 1});
  // 5. a <> -1: no bound.
  CHECK(read(op::ne, sm2::datum_from_int32(-1)) == std::pair<int, int>{1, 1});
}

// Verify that a pruned scan refuses predicates on columns the table has
// not, as a filter does (ISSUE.md 1.14).
// 1. Make a table of two columns, and drop the second.
// 2. Open a pruned scan with a list of three columns: SM_ERR_INVALID.
// 3. Open one with a predicate on the dropped column: SM_ERR_INVALID.
// 4. Open one with no predicate on it: it opens.
TEST_CASE("a pruned scan refuses predicates on no such column") {
  col_db_t db;
  // 1.
  db.begin();
  const uint64_t c = make(db, "pruned_bad", true);
  db.commit();
  db.begin();
  REQUIRE_MESSAGE(sm3::drop_column(db.ss, c, "b") == 0, sm1::errmsg());
  db.commit();
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::col_pred_t p;
  p.op = sm3::col_op_t::eq;
  p.value = sm2::datum_from_int32(1);
  sm3::scan_t *scan = nullptr;
  auto open = [&](const sm3::col_filters_t &filters) {
    return sm3::tbl_scan_pruned(t, {true, false}, filters, 0, UINT64_MAX, scan);
  };
  // 2.
  CHECK(open({{p}, {}, {p}}) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  // 3.
  CHECK(open({{}, {p}}) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  // 4.
  REQUIRE_MESSAGE(open({{p}, {}}) == 0, sm1::errmsg());
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
}

// Verify that an equality prunes a row group by its zonemap and by its
// filter, alone and beside a range on another column, as may_hold tests
// every zonemap before it reads a filter (ISSUE.md 2.10).
// 1. Load a row group of rg_n rows and 10 delta rows: a is 0 .. rg_n - 1,
//    and b is "n0" .. "n6", whose filter is an exact set.
// 2. b = "n9", past the zonemap: only the delta rows come.
// 3. b = "n3x", inside the zonemap and not in the filter: the same.
// 4. b = "n3": the row group comes too.
// 5. a < 0 and b = "n3": the zonemap of a skips the row group.
// 6. a < 5 and b = "n3x": the filter of b skips it.
// 7. a < 5 and b = "n3": it comes.
TEST_CASE("an equality prunes row groups by zonemap and by filter") {
  col_db_t db;
  db.begin();
  const uint64_t c = make(db, "pruned_eq", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, rg_n + 10);

  // The batches of a scan of a under predicates on a and b: those of a row
  // group (rg_n rows) and the delta rows.
  using op = sm3::col_op_t;
  auto read = [&](std::optional<std::pair<op, int32_t>> on_a,
                  const std::string &b_eq) {
    sm3::col_filters_t filters(2);
    if (on_a) {
      sm3::col_pred_t p;
      p.op = on_a->first;
      p.value = sm2::datum_from_int32(on_a->second);
      filters[0].push_back(std::move(p));
    }
    const std::string b = sm2::make_varlena(b_eq);
    sm3::col_pred_t p;
    p.op = op::eq;
    p.value = reinterpret_cast<sm2::datum_t>(b.data());
    filters[1].push_back(std::move(p));
    std::pair<int, int> got{0, 0};
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    sm3::scan_t *scan = nullptr;
    REQUIRE_MESSAGE(sm3::tbl_scan_pruned(t, {true, false}, filters, 0,
                                         UINT64_MAX, scan) == 0,
                    sm1::errmsg());
    for (;;) {
      ty_chunk_vec_t vec{};
      std::shared_ptr<const void> owner;
      std::vector<uint8_t> dead;
      const int rc = next_vec(scan, 0, 100, vec, owner, dead);
      REQUIRE(rc >= 0);
      if (rc == 1)
        break;
      (vec.n == static_cast<uint32_t>(rg_n) ? got.first : got.second)++;
    }
    sm3::tbl_scanend(scan);
    sm3::tbl_close(t);
    db.commit();
    return got;
  };
  const std::pair<int, int> delta{0, 1}, both{1, 1};
  // 2. Past the zonemap.
  CHECK(read(std::nullopt, "n9") == delta);
  // 3. Not in the filter.
  CHECK(read(std::nullopt, "n3x") == delta);
  // 4. In it.
  CHECK(read(std::nullopt, "n3") == both);
  // 5. The zonemap of a.
  CHECK(read(std::pair{op::lt, 0}, "n3") == delta);
  // 6. The filter of b.
  CHECK(read(std::pair{op::lt, 5}, "n3x") == delta);
  // 7. Neither.
  CHECK(read(std::pair{op::lt, 5}, "n3") == both);
}

// Verify a ref to a row group's row as datums goes stale as a ref to
// bytes does.
// 1. Load R rows of w; in a transaction, set a savepoint and read the
//    first row by ref alone.
// 2. Roll back to the savepoint: the ref, if not stale, still gives
//    the row's datums.
// 3. release_all_pins: the ref is stale, and the cursor reads on.
// 4. The next row makes the ref before it stale.
TEST_CASE("a ref to a row group's datums goes stale as a ref to bytes") {
  col_db_t db;
  db.begin();
  uint64_t w = make_kinds(db);
  db.commit();
  // 1. A row group; the first row by ref.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < rg_n; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, r.d, r.null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(row_groups(db, w) >= 1);
  db.begin();
  REQUIRE(sm3::savepoint(db.ss) == 1);
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  sm3::pin_ref_t ref;
  REQUIRE(sm3::tbl_scannxt(scan, id, ref) == 0);
  REQUIRE(sm3::tbl_scan_place(scan).rg_id != 0);
  sm2::datum_t d[kinds_row_t::n];
  bool nl[kinds_row_t::n];
  REQUIRE(sm3::pin_deform(ref, 0, kinds_row_t::n, d, nl) == 0);
  const auto first = datum_of(t, 5, d[5], nl[5]);
  // 2. The rollback.
  REQUIRE(sm3::rollback(db.ss, 1) == 0);
  if (sm3::pin_deform(ref, 0, kinds_row_t::n, d, nl) == 0) {
    CHECK(datum_of(t, 5, d[5], nl[5]) == first);
  } else {
    CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  }
  // 3. release_all_pins.
  sm3::release_all_pins(db.ss);
  std::string_view v;
  CHECK(sm3::pin_tuple(ref, v) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm3::pin_deform(ref, 0, kinds_row_t::n, d, nl) == -1);
  REQUIRE(sm3::tbl_scannxt(scan, id, ref) == 0);
  REQUIRE(sm3::pin_tuple(ref, v) == 0);
  // 4. The next row.
  sm3::pin_ref_t before = ref;
  REQUIRE(sm3::tbl_scannxt(scan, id, ref) == 0);
  CHECK(sm3::pin_deform(before, 0, kinds_row_t::n, d, nl) == -1);
  CHECK(sm3::pin_deform(ref, 0, kinds_row_t::n, d, nl) == 0);
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
}

// Verify a pin_deform that rewinds refills the attributes before from,
// for a row group's row read as bytes and as datums.
// 1. Load one row group of w; its first row starts with the integer 0.
// 2. For each of the two modes, open a scan and read its first row.
// 3. Deform attributes 0 to 1: the first values.
// 4. Deform from attribute 1 to 2 into arrays of sentinels: a rewind.
// 5. Attribute 0 in them is the first values', not a sentinel.
// 6. Deform from attribute 3 to 5 into new sentinels: a resume fills
//    from where the last deform stopped, attribute 2, not from 3.
TEST_CASE("a rewinding pin_deform refills the attributes before from") {
  col_db_t db;
  db.begin();
  uint64_t w = make_kinds(db);
  db.commit();
  // 1. One row group.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < rg_n; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, r.d, r.null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(row_groups(db, w) >= 1);
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IS, t) == 0);
  for (const bool by_datums : {false, true}) {
    CAPTURE(by_datums);
    // 2. The first row, by ref with its bytes, or by ref alone.
    sm3::scan_t *scan = nullptr;
    REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
    uint64_t id;
    sm3::pin_ref_t ref;
    std::string_view tuple;
    REQUIRE((by_datums ? sm3::tbl_scannxt(scan, id, ref)
                       : sm3::tbl_scannxt(scan, id, ref, tuple)) == 0);
    REQUIRE(sm3::tbl_scan_place(scan).rg_id != 0);
    // 3. The first values.
    sm2::datum_t first[2];
    bool first_null[2];
    REQUIRE(sm3::pin_deform(ref, 0, 2, first, first_null) == 0);
    CHECK(sm2::datum_to_int32(first[0]) == 0);
    // 4. The rewind, into sentinels.
    sm2::datum_t d[2] = {sm2::datum_from_int32(12345), 0};
    bool nl[2] = {true, true};
    REQUIRE(sm3::pin_deform(ref, 1, 2, d, nl) == 0);
    // 5. Attribute 0 is refilled.
    CHECK(d[0] == first[0]);
    CHECK(nl[0] == first_null[0]);
    CHECK(!nl[0]);
    // 6. A resume from past where the last deform stopped.
    sm2::datum_t e[5] = {};
    bool en[5];
    std::fill(en, en + 5, true);
    REQUIRE(sm3::pin_deform(ref, 3, 5, e, en) == 0);
    CHECK(!en[2]);
    sm3::tbl_scanend(scan);
  }
  sm3::tbl_close(t);
  db.commit();
}

// Verify the seal moves the delta store's first rows into a row group,
// and seals no partial one.
// 1. Insert R + R/5 rows one at a time: all in the delta store.
// 2. Seal: one row group of R; a scan gives every row once.
// 3. Seal again: R/5 rows are too few, nothing changes.
// 4. After a restart, every row once still.
TEST_CASE("the seal moves rows into a row group, never a partial one") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  const int n = rg_n + rg_n / 5;
  insert_rows(db, c, 0, n);
  CHECK(row_groups(db, c) == 0);
  // 2. The seal.
  CHECK(seal(db.ss, c));
  CHECK(row_groups(db, c) == 1);
  auto rows = scan_rows(db, c);
  REQUIRE(rows.size() == size_t(n));
  CHECK(rows[n - 1] == "n" + std::to_string((n - 1) % 7));
  CHECK(where(db, c, 5).first.rg_id != 0);
  CHECK(where(db, c, rg_n + rg_n / 10).first.rg_id == 0);
  // 3. Too few rows.
  CHECK_FALSE(seal(db.ss, c));
  CHECK(row_groups(db, c) == 1);
  CHECK(scan_rows(db, c).size() == size_t(n));
  // 4. After a restart.
  db.reload();
  CHECK(scan_rows(db, c).size() == size_t(n));
}

// Verify the seal passes over a locked row, and a writer whose
// snapshot is older than the seal follows the row it moved.
// 1. Insert R + 1 rows; S2 locks a = 3 FOR UPDATE.
// 2. Seal: R rows sealed, a = 3 left in the delta store.
// 3. R (REPEATABLE READ) began before a second seal of rows R + 1 to
//    2R; it updates a = R + R/2 by its delta name (0, _id): it
//    follows the row to its row group, and commits.
// 4. A scan gives a = R + R/2 once, with R's value.
TEST_CASE("the seal passes over a locked row; a writer follows a sealed row") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, and a lock on one.
  insert_rows(db, c, 0, rg_n + 1);
  auto [rg3, id3] = where(db, c, 3);
  CHECK(rg3.rg_id == 0);
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  REQUIRE(sm3::tbl_lock(t2, id3, sm1::SM_LOCKMODE_EX) == 0);
  // 2. The seal passes it over.
  sm1::session_t *s3 = db.open();
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s3, ss3) == 0);
  CHECK(seal(ss3, c));
  CHECK(where(db, c, 3).first.rg_id == 0);
  CHECK(where(db, c, 4).first.rg_id != 0);
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  // 3. R, then a second seal, then R's update.
  const int x = rg_n + rg_n / 2;
  insert_rows(db, c, rg_n + 1, 2 * rg_n + 1);
  auto [rgx, idx] = where(db, c, x);
  CHECK(rgx.rg_id == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  std::string_view tuple;
  REQUIRE(sm3::tbl_read(t2, idx, tuple) == 0);
  CHECK(seal(ss3, c));
  CHECK(where(db, c, x).first.rg_id != 0);
  row_t r(x, "r");
  REQUIRE_MESSAGE(sm3::tbl_update_at(t2, {}, idx, r.d, r.null) == 0,
                  sm1::errmsg());
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  // 4. Once, with R's value.
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(2 * rg_n + 1));
  CHECK(rows[x] == "r");
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

namespace {

/* The regular files under the colstore directories of db's home. */
size_t colstore_files(col_db_t &db) {
  size_t n = 0;
  for (const auto &e :
       std::filesystem::recursive_directory_iterator(db.path())) {
    n += e.is_regular_file() &&
         e.path().string().find("/colstore/") != std::string::npos;
  }
  return n;
}

} // namespace

// Verify a seal that a locked row leaves short of a full row group
// aborts in its own transaction, and leaves nothing: no row group, no
// file, and every row in the delta store.
// 1. Insert R rows, a full row group; S2 locks a = 3 FOR UPDATE.
// 2. The seal passes a = 3 over and takes too few: it seals nothing,
//    and no row group or file is left; a = 4 is in the delta store.
// 3. The seal refuses a session with a transaction open.
// 4. S2 commits: the seal takes all R rows into a row group.
TEST_CASE("a seal short of a full row group aborts and leaves nothing") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, and a lock on one.
  insert_rows(db, c, 0, rg_n);
  auto [rg3, id3] = where(db, c, 3);
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  REQUIRE(sm3::tbl_lock(t2, id3, sm1::SM_LOCKMODE_EX) == 0);
  // 2. Too few: nothing left.
  CHECK_FALSE(seal(db.ss, c));
  CHECK(row_groups(db, c) == 0);
  CHECK(colstore_files(db) == 0);
  CHECK(where(db, c, 4).first.rg_id == 0);
  CHECK(scan_rows(db, c).size() == size_t(rg_n));
  // 3. Not inside a transaction.
  db.begin();
  bool sealed = true;
  CHECK(sm3::tbl_seal(db.ss, c, sealed) == -1);
  CHECK_FALSE(sealed);
  db.commit();
  // 4. The lock goes: a full row group.
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  CHECK(seal(db.ss, c));
  CHECK(row_groups(db, c) == 1);
  CHECK(colstore_files(db) > 0);
  CHECK(where(db, c, 3).first.rg_id != 0);
  sm3::session_close(ss2);
}

namespace {

/* The files of table c of db on disk, under colstore/<storeid>/. */
size_t files_of(col_db_t &db, uint64_t c) {
  std::shared_ptr<const sm3::table_def_t> def = sm3::cat_get_table(db.cat, c);
  std::string dir = "/colstore/" + std::to_string(def->storeid) + "/";
  size_t n = 0;
  for (const auto &e :
       std::filesystem::recursive_directory_iterator(db.path())) {
    n +=
        e.is_regular_file() && e.path().string().find(dir) != std::string::npos;
  }
  return n;
}

} // namespace

// Verify a prepared bulk load's row groups survive a restart, and the
// prepared transaction's fate then settles their files.
// 1. Load R rows into c and prepare it as "ga"; load R rows into d
//    and prepare it as "gb"; restart.
// 2. Both tables' files are there, and no row is seen yet.
// 3. COMMIT PREPARED "ga": c has one row group and every row.
// 4. ROLLBACK PREPARED "gb": d's files are gone at once, and d has no
//    row.
TEST_CASE("a prepared bulk load's row groups survive a restart") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  uint64_t d = make(db, "d", true);
  db.commit();
  // 1. Two prepared loads, each in a session of its own, and the
  //    restart.
  auto load_prepared = [&](uint64_t oid, const char *gid) {
    sm3::session_t *ss2 = nullptr;
    REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
    REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss2, oid, sm1::SM_LOCKMODE_IX, t) == 0);
    sm3::loader_t *l = nullptr;
    REQUIRE_MESSAGE(sm3::tbl_load_open(t, l) == 0, sm1::errmsg());
    for (int i = 0; i < rg_n; i++) {
      row_t r(i, "n");
      uint64_t id = 0;
      REQUIRE_MESSAGE(sm3::tbl_load_add(l, r.d, r.null, id) == 0,
                      sm1::errmsg());
    }
    REQUIRE_MESSAGE(sm3::tbl_load_close(l) == 0, std::string(sm1::errmsg()));
    sm3::tbl_close(t);
    REQUIRE_MESSAGE(sm3::prepare(ss2, gid) == 0, sm1::errmsg());
    sm3::session_close(ss2);
  };
  load_prepared(c, "ga");
  load_prepared(d, "gb");
  db.reload();
  // 2. Kept, and not seen.
  CHECK(files_of(db, c) > 0);
  CHECK(files_of(db, d) > 0);
  CHECK(scan_rows(db, c).empty());
  // 3. ga commits.
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "ga") == 0, sm1::errmsg());
  CHECK(row_groups(db, c) == 1);
  CHECK(scan_rows(db, c).size() == size_t(rg_n));
  // 4. gb rolls back.
  REQUIRE_MESSAGE(sm3::abort_prepared(db.ss, "gb") == 0, sm1::errmsg());
  CHECK(files_of(db, d) == 0);
  CHECK(row_groups(db, d) == 0);
  CHECK(scan_rows(db, d).empty());
}

// Verify the seal's job seals a delta store once a transaction's
// commit makes it a row group's worth, and not before.
// 1. Attach a sealer to the catalog.
// 2. Commit R - 1 inserts: nothing is queued; no row group.
// 3. Commit one more: the table is queued and sealed.
// 4. A scan gives every row once.
TEST_CASE("the seal's job seals a delta store at a row group's worth") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The sealer.
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  // 2. Not yet.
  insert_rows(db, c, 0, rg_n - 1);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  // 3. Now.
  insert_rows(db, c, rg_n - 1, rg_n);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  // 4. Every row once.
  CHECK(scan_rows(db, c).size() == size_t(rg_n));
  sm3::sealer_detach(db.cat);
}

namespace {

/* Compact version rv of c in a transaction of its own; done. */
bool compact(sm3::session_t *ss, uint64_t c, rgv_t rv) {
  REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  bool done = false;
  REQUIRE_MESSAGE(sm3::tbl_compact_rg(t, rv.rg_id, rv.ver, done) == 0,
                  sm1::errmsg());
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss) == 0);
  return done;
}

/* Eliminate version rv of c in a transaction of its own; done. */
bool eliminate(sm3::session_t *ss, uint64_t c, rgv_t rv) {
  REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  bool done = false;
  REQUIRE_MESSAGE(sm3::tbl_eliminate_rg(t, rv.rg_id, rv.ver, done) == 0,
                  sm1::errmsg());
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss) == 0);
  return done;
}

/* Delete rows a = from .. to - 1 of c by their names. */
void delete_rows(col_db_t &db, uint64_t c, int from, int to) {
  // One scan names every row of the range, in order of a: a scan a row
  // would read the table to - from times.
  std::map<int32_t, std::pair<sm3::place_t, uint64_t>> found;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
    int32_t a = null[0] ? INT32_MIN : sm2::datum_to_int32(d[0]);
    if (!null[0] && a >= from && a < to) {
      found[a] = {sm3::tbl_scan_place(scan), id};
    }
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  // Every row of the range is there.
  REQUIRE(found.size() == static_cast<size_t>(to - from));
  std::vector<std::pair<sm3::place_t, uint64_t>> names;
  for (const auto &[a, name] : found) {
    names.push_back(name);
  }
  // Delete them by name, in a transaction of their own.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (auto [rg, id] : names) {
    REQUIRE(sm3::tbl_delete_at(t, rg, id) == 0);
  }
  sm3::tbl_close(t);
  db.commit();
}

} // namespace

// Verify RG compaction rewrites a row group's live rows into its next
// version, and gives up on a writer of the row group in flight.
// 1. Load R rows: one row group; delete a = 0 .. 29.
// 2. S2 deletes a = 50, in flight: compaction gives up, and nothing
//    changes.
// 3. S2 commits: compaction makes the next version, of R - 31 rows,
//    and the old one is gone; a scan gives R - 31 rows, without
//    a = 50.
TEST_CASE("RG compaction rewrites live rows, and gives up on a writer") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, some deleted.
  load_rows(db, c, rg_n);
  rgv_t rg = rgv(where(db, c, 100).first);
  REQUIRE(rg.rg_id != 0);
  delete_rows(db, c, 0, 30);
  // 2. A writer in flight.
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  auto [p50, id50] = where(db, c, 50);
  REQUIRE(sm3::tbl_delete_at(t2, p50, id50) == 0);
  sm1::session_t *s3 = db.open();
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s3, ss3) == 0);
  CHECK_FALSE(compact(ss3, c, {rg}));
  CHECK(rgv(where(db, c, 100).first) == rg);
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  // 3. Now.
  CHECK(compact(ss3, c, {rg}));
  CHECK(row_groups(db, c) == 1);
  rgv_t rg2 = rgv(where(db, c, 100).first);
  CHECK(rg2.rg_id != 0);
  CHECK(rg2 != rg);
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - 31));
  CHECK(rows.count(50) == 0);
  CHECK(rows.count(51) == 1);
  CHECK(rows.count(10) == 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a row group job that gives up or fails leaves no savepoint and
// no statement behind in the caller's transaction (ISSUE.md 1.42).
// 1. Load R rows: one row group. S2 deletes a = 50, in flight.
// 2. In one transaction, with a savepoint set: compactions and
//    eliminations give up, more of them than sm1 holds savepoints, and one
//    of a version that is not there fails with SM_ERR_NOTFOUND.
// 3. The next savepoint is the second; a row inserted under it goes with
//    its rollback, and one inserted under the first stays.
// 4. S2 commits, and the job compacts in that same transaction.
TEST_CASE("a row group job that gives up leaves no savepoint") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, and a writer in flight.
  load_rows(db, c, rg_n);
  const rgv_t rg = rgv(where(db, c, 100).first);
  auto [p50, id50] = where(db, c, 50);
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  REQUIRE(sm3::tbl_delete_at(t2, p50, id50) == 0);
  sm3::tbl_close(t2);
  // 2. The jobs.
  db.begin();
  REQUIRE(sm3::savepoint(db.ss) == 1);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  bool done = true;
  for (int i = 0; i <= sm1::max_savepoints / 2; i++) {
    REQUIRE_MESSAGE(sm3::tbl_compact_rg(t, rg.rg_id, rg.ver, done) == 0,
                    sm1::errmsg());
    CHECK_FALSE(done);
    REQUIRE_MESSAGE(sm3::tbl_eliminate_rg(t, rg.rg_id, rg.ver, done) == 0,
                    sm1::errmsg());
    CHECK_FALSE(done);
  }
  CHECK(sm3::tbl_compact_rg(t, rg.rg_id + 1000, 0, done) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  // 3. The savepoints.
  row_t kept(rg_n, "kept"), undone(rg_n + 1, "undone");
  uint64_t id;
  REQUIRE(sm3::tbl_insert(t, kept.d, kept.null, id) == 0);
  REQUIRE(sm3::savepoint(db.ss) == 2);
  REQUIRE(sm3::tbl_insert(t, undone.d, undone.null, id) == 0);
  REQUIRE(sm3::rollback(db.ss, 2) == 0);
  REQUIRE(sm3::forget(db.ss, 2) == 0);
  REQUIRE(sm3::forget(db.ss, 1) == 0);
  // 4. The job, now.
  REQUIRE(sm3::commit(ss2) == 0);
  REQUIRE_MESSAGE(sm3::tbl_compact_rg(t, rg.rg_id, rg.ver, done) == 0,
                  sm1::errmsg());
  CHECK(done);
  sm3::tbl_close(t);
  db.commit();
  CHECK(rgv(where(db, c, 100).first) == rg + 1);
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n));
  CHECK(rows.count(50) == 0);
  CHECK(rows.count(rg_n) == 1);
  CHECK(rows.count(rg_n + 1) == 0);
  sm3::session_close(ss2);
}

// Verify a compaction job on a version another session retired finds
// no version, though its transaction's snapshot still sees it
// (ISSUE.md 2.25).
// 1. Load R rows and delete a fifth of them and more.
// 2. A (REPEATABLE READ) reads; B compacts the row group and commits.
// 3. A compacts the old version: SM_ERR_NOTFOUND.
TEST_CASE("RG compaction of a retired version finds none") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  load_rows(db, c, rg_n);
  const sm3::place_t rg = where(db, c, 0).first;
  // 1. The deletes.
  delete_rows(db, c, 0, rg_n / 4);
  // 2. The snapshot, then the compaction behind it.
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  db.begin(sm1::xctlevel_t::repeatable_read);
  sm3::table_t *t = nullptr, *t2 = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  REQUIRE(sm3::tbl_scannxt(scan, id, tuple) == 0);
  CHECK(sm3::tbl_scan_place(scan).ver == rg.ver);
  sm3::tbl_scanend(scan);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  bool done = false;
  REQUIRE_MESSAGE(sm3::tbl_compact_rg(t2, rg.rg_id, rg.ver, done) == 0,
                  sm1::errmsg());
  CHECK(done);
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  // 3. The old version is retired.
  CHECK(sm3::tbl_compact_rg(t, rg.rg_id, rg.ver, done) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  sm3::tbl_close(t);
  db.commit();
  sm3::session_close(ss2);
}

// Verify a writer whose snapshot is older than RG compaction follows
// a moved row to its new row group.
// 1. Load R rows; R (REPEATABLE READ) reads; RG compaction runs.
// 2. R deletes a = 7 at its old name: it follows the row to
//    the new row group, and commits.
// 3. A scan gives R - 1 rows, and no a = 7.
TEST_CASE("a writer follows a row RG compaction moved") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  load_rows(db, c, rg_n);
  auto [rg7, id7] = where(db, c, 7);
  // 1. R, then RG compaction.
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  std::string_view tuple;
  CHECK(sm3::tbl_read(t2, id7, tuple) == 0);
  sm1::session_t *s3 = db.open();
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s3, ss3) == 0);
  CHECK(compact(ss3, c, {rgv(rg7)}));
  // 2. R's delete at the old name.
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t2, rg7, id7) == 0, sm1::errmsg());
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  // 3. Gone.
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - 1));
  CHECK(rows.count(7) == 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify the sealer compacts a row group that committed deletes
// have made a fifth dead, with row groups of 100 rows.
// 1. Row groups of 0 rows, or of more than rg_max_rows, are refused.
//    Attach a sealer; load 100 rows: one row group.
// 2. Delete 19 of its rows: not yet a fifth; nothing is queued.
// 3. Delete one more: the row group is queued and compacted into a
//    new one of 80 rows.
TEST_CASE("the sealer compacts a row group a fifth dead") {
  col_db_t db(100);
  CHECK(sm3::cat_set_rg_rows(db.cat, 0) == -1);
  CHECK(sm3::cat_set_rg_rows(db.cat, sm3::rg_max_rows + 1) == -1);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The sealer, and the rows.
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  load_rows(db, c, 100);
  rgv_t rg = rgv(where(db, c, 50).first);
  REQUIRE(rg.rg_id != 0);
  REQUIRE(row_groups(db, c) == 1);
  // 2. Not yet.
  delete_rows(db, c, 0, 19);
  sm3::sealer_wait_idle(db.cat);
  CHECK(rgv(where(db, c, 50).first) == rg);
  // 3. Now.
  delete_rows(db, c, 19, 20);
  sm3::sealer_wait_idle(db.cat);
  rgv_t rg2 = rgv(where(db, c, 50).first);
  CHECK(rg2.rg_id != 0);
  CHECK(rg2 != rg);
  CHECK(row_groups(db, c) == 1);
  CHECK(scan_rows(db, c).size() == 80);
  sm3::sealer_detach(db.cat);
}

namespace {

/* Row tuple's a and b, b "-" if null. */
std::pair<int32_t, std::string> decode(sm3::table_t *t,
                                       std::string_view tuple) {
  sm2::datum_t d[2];
  bool null[2];
  REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
  std::string v = "-";
  if (!null[1]) {
    std::string_view bytes;
    REQUIRE(sm2::datum_bytes(&sm2::type_text, -1, d[1], bytes) == 0);
    v = std::string(sm2::varlena_payload(bytes));
  }
  return {null[0] ? -1 : sm2::datum_to_int32(d[0]), v};
}

} // namespace

// Verify a read and a write of a column store table's row by its _id
// alone find the row in its row group, as digres names a row it has
// not just scanned (QUESTION.md 3).
// 1. Load R + R/2 rows: a row group of a 0..R-1, and the delta store.
// 2. Read a = 5 by its _id: as the snapshot sees it, the newest
//    under its lock, and into a pin.
// 3. Update a = 5 by its _id: the new version is in the delta store.
// 4. Delete a = 6 by its _id, with the row as it was handed back; a
//    second delete finds no row.
// 5. After RG compaction moves a = 8, read and delete it by its _id.
TEST_CASE("a read and a write by _id alone find a row of a row group") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, rg_n + rg_n / 2);
  auto [rg5, id5] = where(db, c, 5);
  auto [rg6, id6] = where(db, c, 6);
  REQUIRE(rg5.rg_id != 0);
  REQUIRE(rgv(rg6) == rgv(rg5));
  // 2. The reads, at READ COMMITTED: a newest read needs it.
  db.begin(sm1::xctlevel_t::read_committed);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  std::string_view tuple;
  REQUIRE_MESSAGE(sm3::tbl_read(t, id5, tuple) == 0, sm1::errmsg());
  CHECK(decode(t, tuple) == std::pair<int32_t, std::string>(5, "n5"));
  // A newest read is under the row's lock, as after a write since.
  REQUIRE(sm3::tbl_lock(t, id5, sm1::SM_LOCKMODE_SH) == 0);
  REQUIRE(sm3::tbl_lock(t, id6, sm1::SM_LOCKMODE_SH) == 0);
  REQUIRE_MESSAGE(sm3::tbl_read_latest(t, id5, tuple) == 0,
                  std::string(sm1::errmsg()));
  CHECK(decode(t, tuple).first == 5);
  sm3::pin_ref_t ref{};
  // A pin has the row as datums, and makes its bytes when asked.
  REQUIRE(sm3::tbl_read(t, id5, ref, tuple) == 0);
  CHECK(tuple.empty());
  REQUIRE(sm3::pin_tuple(ref, tuple) == 0);
  CHECK(decode(t, tuple).first == 5);
  REQUIRE(sm3::tbl_read_latest(t, id6, ref, tuple) == 0);
  REQUIRE(sm3::pin_tuple(ref, tuple) == 0);
  CHECK(decode(t, tuple).first == 6);
  // 3. The update.
  row_t r5(5, "five");
  REQUIRE_MESSAGE(sm3::tbl_update(t, id5, r5.d, r5.null) == 0, sm1::errmsg());
  // 4. The delete, and again.
  std::string_view old;
  REQUIRE_MESSAGE(sm3::tbl_delete(t, id6, ref, old) == 0, sm1::errmsg());
  REQUIRE(sm3::pin_tuple(ref, old) == 0);
  CHECK(decode(t, old) == std::pair<int32_t, std::string>(6, "n6"));
  CHECK(sm3::tbl_delete(t, id6) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  CHECK(sm3::tbl_read(t, id6, tuple) == 1);
  sm3::unpin(ref);
  sm3::tbl_close(t);
  db.commit();
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n + rg_n / 2 - 1));
  CHECK(rows[5] == "five");
  CHECK(rows.count(6) == 0);
  CHECK(where(db, c, 5).first.rg_id == 0);
  // 5. A row RG compaction moved.
  auto [rg8, id8] = where(db, c, 8);
  REQUIRE(compact(db.ss, c, {rgv(rg8)}));
  CHECK(rgv(where(db, c, 8).first) != rgv(rg8));
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::tbl_read(t, id8, tuple) == 0);
  CHECK(decode(t, tuple).first == 8);
  REQUIRE_MESSAGE(sm3::tbl_delete(t, id8) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  CHECK(scan_rows(db, c).count(8) == 0);
}

// Verify ANALYZE's sample of a column store table: an exact row count,
// the rows its row groups store less the deleted ones, none of the delta
// store's, and the CGs' bytes in the table's size (../COLSTATS_PLAN.md
// §3.4).
// 1. Load 2R + R/2 rows: two row groups, R/2 in the delta store.
// 2. Delete 10 rows of the first row group, one of them a row it stores;
//    insert 7 rows into the delta store.
// 3. Sample at target 1, 300 rows: 2R + R/2 - 3 live, exactly, 2R - 10 of
//    them in row groups; the 60 rows stored, less those deleted, each a
//    live row of a row group, in the order of the rows.
// 4. The table's size counts the CGs' bytes on disk.
TEST_CASE("ANALYZE samples the rows a column store table's row groups store") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The load.
  load_rows(db, c, 2 * rg_n + rg_n / 2);
  REQUIRE(row_groups(db, c) == 2);
  // 2. The deletes and the inserts.
  sm3::rg_stats_t stored;
  {
    const sm3::place_t first = where(db, c, 0).first;
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    REQUIRE(sm3::col_stats(t, first.rg_id, first.ver, stored) == 0);
    sm3::tbl_close(t);
    db.commit();
  }
  REQUIRE(stored.rows.size() == sm3::rg_stats_rows);
  // Row a of the load is at rno a of the first row group.
  std::set<int32_t> gone = {int32_t(stored.rows[7].first)};
  for (int32_t a = 0; gone.size() < 10; a++) {
    gone.insert(a);
  }
  size_t stored_gone = 0;
  for (const auto &row : stored.rows) {
    stored_gone += gone.count(int32_t(row.first));
  }
  for (int32_t a : gone) {
    auto [rg, id] = where(db, c, a);
    REQUIRE(rg.rg_id != 0);
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    REQUIRE_MESSAGE(sm3::tbl_delete_at(t, rg, id) == 0, sm1::errmsg());
    sm3::tbl_close(t);
    db.commit();
  }
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int32_t a = 3 * rg_n; a < 3 * rg_n + 7; a++) {
    row_t r(a, "new");
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_insert(t, r.d, r.null, id) == 0, sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
  // 3. The sample.
  db.begin(sm1::xctlevel_t::repeatable_read);
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  std::mt19937_64 rng(42);
  sm3::sample_t s;
  REQUIRE_MESSAGE(sm3::sample_table(t, 1, rng, s) == 0, sm1::errmsg());
  CHECK(s.live_rows == 2 * rg_n + rg_n / 2 - 3);
  CHECK(s.rows_read == size_t(2 * rg_n + rg_n / 2 - 3));
  CHECK(s.rg_rows == 2 * rg_n - 10);
  CHECK(s.runs == 2);
  CHECK(s.rows.size() == 2 * sm3::rg_stats_rows - stored_gone);
  int32_t last = -1;
  for (const sm3::sample_row_t &row : s.rows) {
    const int32_t a = stored_int4(row.tuple, 0);
    CHECK(gone.count(a) == 0);
    CHECK(a > last);
    CHECK(a < 2 * rg_n);
    last = a;
  }
  // 4. The size.
  uint64_t disk = 0, mem = 0;
  REQUIRE(sm3::tbl_size(t, disk, mem) == 0);
  CHECK(disk > 0);
  sm3::tbl_close(t);
  db.commit();
}

namespace {

/*
 * Each row of c by its a: column col's integer value, -1 if null; a
 * and col int4 or int8.
 */
std::map<int64_t, int64_t> scan_col(col_db_t &db, uint64_t c, size_t col) {
  std::map<int64_t, int64_t> out;
  db.begin(sm1::xctlevel_t::repeatable_read);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  const sm3::table_def_t &def = sm3::tbl_def(t);
  auto value = [&](std::string_view tuple, size_t i) -> int64_t {
    sm2::datum_t d;
    bool null;
    REQUIRE(sm2::tup_decode(def.desc, tuple, i, d, null) == 0);
    if (null) {
      return -1;
    }
    return def.columns[i].type == &sm2::type_int8 ? sm2::datum_to_int64(d)
                                                  : sm2::datum_to_int32(d);
  };
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    out[value(tuple, 0)] = value(tuple, col);
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  return out;
}

/* The versions of c's row groups its transaction sees. */
std::vector<rgv_t> rg_ids(col_db_t &db, uint64_t c) {
  std::vector<rgv_t> out;
  db.begin();
  std::shared_ptr<const sm3::table_def_t> def = sm3::cat_get_table(db.cat, c);
  std::vector<sm1::fileset_t> sets;
  REQUIRE(sm1::fileset_list(db.s, def->storeid, sets) == 0);
  for (const sm1::fileset_t &f : sets) {
    out.push_back({f.rg_id, f.ver});
  }
  db.commit();
  return out;
}

/* The attnums of the CGs of c's row groups, the _id CG's left out. */
std::set<int32_t> cg_attnums(col_db_t &db, uint64_t c) {
  std::set<int32_t> out;
  db.begin();
  std::shared_ptr<const sm3::table_def_t> def = sm3::cat_get_table(db.cat, c);
  std::vector<sm1::fileset_t> sets;
  REQUIRE(sm1::fileset_list(db.s, def->storeid, sets) == 0);
  for (const auto &[rg_id, ver, value] : sets) {
    sm3::rg_meta_t meta;
    REQUIRE(sm3::rg_meta_decode(value, meta) == 0);
    for (const sm3::rg_col_t &col : meta.cols) {
      if (col.attnum >= 0) {
        out.insert(col.attnum);
      }
    }
  }
  db.commit();
  return out;
}

} // namespace

// Verify a column store table's DDL (../COLSTORE.md §14): ADD COLUMN
// with no rewrite, DROP COLUMN, a rewrite, and TRUNCATE.
// 1. Load R + R/2 rows: a row group, and R/2 in the delta store.
// 2. ADD COLUMN z with a missing value of 42: every row reads 42,
//    the row group's from no CG. A NOT NULL column with no missing
//    value is refused, as the row group holds rows.
// 3. DROP COLUMN b: every row reads b as null, and RG compaction
//    leaves b's CG out of the new row group, z's in.
// 4. ALTER COLUMN a TYPE int8, a rewrite: the new store has a row
//    group, as a bulk load would make, and every a is converted.
// 5. TRUNCATE: no row and no row group.
TEST_CASE("a column store table's DDL") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  const int n = rg_n + rg_n / 2;
  load_rows(db, c, n);
  REQUIRE(row_groups(db, c) == 1);
  // 2. ADD COLUMN.
  int32_t v42 = 42;
  std::string missing(reinterpret_cast<const char *>(&v42), 4);
  db.begin();
  REQUIRE_MESSAGE(sm3::add_column(db.ss, c,
                                  {"z", sm2::type_int4.code, -1, false},
                                  std::string_view(missing)) == 0,
                  sm1::errmsg());
  db.commit();
  auto z = scan_col(db, c, 2);
  REQUIRE(z.size() == size_t(n));
  CHECK(z[0] == 42);
  CHECK(z[rg_n - 1] == 42);
  CHECK(z[n - 1] == 42);
  db.begin();
  CHECK(sm3::add_column(db.ss, c, {"w", sm2::type_int4.code, -1, true},
                        std::nullopt) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTNULL);
  REQUIRE(sm3::abort(db.ss) == 0);
  // 3. DROP COLUMN.
  db.begin();
  REQUIRE_MESSAGE(sm3::drop_column(db.ss, c, "b") == 0, sm1::errmsg());
  db.commit();
  CHECK(cg_attnums(db, c) == std::set<int32_t>{0, 1});
  for (rgv_t rv : rg_ids(db, c)) {
    REQUIRE(compact(db.ss, c, rv));
  }
  CHECK(cg_attnums(db, c) == std::set<int32_t>{0, 2});
  z = scan_col(db, c, 2);
  CHECK(z.size() == size_t(n));
  CHECK(z[5] == 42);
  CHECK(scan_col(db, c, 1)[5] == -1);
  // 4. The rewrite.
  sm3::column_conv_fn conv = [](std::span<const sm2::datum_t> v,
                                std::span<const bool> n, std::string &out,
                                bool &out_null) {
    out_null = n[0];
    int64_t a = out_null ? 0 : sm2::datum_to_int32(v[0]);
    out.assign(reinterpret_cast<const char *>(&a), 8);
    return 0;
  };
  db.begin();
  REQUIRE_MESSAGE(sm3::alter_column_type(db.ss, c, "a",
                                         {sm2::type_int8.code, -1}, &conv) == 0,
                  sm1::errmsg());
  db.commit();
  CHECK(row_groups(db, c) == 1);
  z = scan_col(db, c, 2);
  REQUIRE(z.size() == size_t(n));
  CHECK(z.begin()->first == 0);
  CHECK(z.rbegin()->first == n - 1);
  CHECK(z[rg_n + rg_n / 4] == 42);
  // 5. TRUNCATE.
  db.begin();
  REQUIRE_MESSAGE(sm3::truncate_table(db.ss, c) == 0, sm1::errmsg());
  db.commit();
  CHECK(row_groups(db, c) == 0);
  CHECK(scan_col(db, c, 2).empty());
}

namespace {

/* The rows of c's row groups, as their RG keys count them. */
uint64_t rg_rows(col_db_t &db, uint64_t c) {
  uint64_t n = 0;
  db.begin();
  std::shared_ptr<const sm3::table_def_t> def = sm3::cat_get_table(db.cat, c);
  std::vector<sm1::fileset_t> sets;
  REQUIRE(sm1::fileset_list(db.s, def->storeid, sets) == 0);
  for (const auto &[rg_id, ver, value] : sets) {
    sm3::rg_meta_t meta;
    REQUIRE(sm3::rg_meta_decode(value, meta) == 0);
    n += meta.rows;
  }
  db.commit();
  return n;
}

/* Delete the first n live rows of version rg of c, by their names. */
void delete_in(col_db_t &db, uint64_t c, rgv_t rg, size_t n) {
  std::vector<std::pair<sm3::place_t, uint64_t>> ids;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (ids.size() < n && sm3::tbl_scannxt(scan, id, tuple) == 0) {
    if (rgv(sm3::tbl_scan_place(scan)) == rg) {
      ids.emplace_back(sm3::tbl_scan_place(scan), id);
    }
  }
  sm3::tbl_scanend(scan);
  REQUIRE(ids.size() == n);
  for (auto [place, x] : ids) {
    REQUIRE_MESSAGE(sm3::tbl_delete_at(t, place, x) == 0, sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
}

} // namespace

// Verify the sealer eliminates a row group under half live: its
// rows go into the delta store, and the seal takes them again with
// others (../COLSTORE.md §11.3).
// 1. Load R rows; attach a sealer; delete 3R/5: the row group is
//    queued, and, under half live, eliminated.
// 2. No row group: the live rows are in the delta store, once each.
// 3. Insert 3R/5 rows: the seal makes one row group of R.
TEST_CASE("the sealer eliminates a row group under half live") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; the sealer; the deletes.
  const int dead = rg_n * 3 / 5;
  load_rows(db, c, rg_n);
  std::vector<rgv_t> first = rg_ids(db, c);
  REQUIRE(first.size() == 1);
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  delete_in(db, c, first[0], dead);
  sm3::sealer_wait_idle(db.cat);
  // 2. In the delta store.
  CHECK(row_groups(db, c) == 0);
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - dead));
  CHECK(rows.count(dead - 1) == 0);
  CHECK(rows.count(dead) == 1);
  CHECK(rows.count(rg_n - 1) == 1);
  CHECK(where(db, c, dead).first.rg_id == 0);
  // 3. Sealed again.
  insert_rows(db, c, rg_n, rg_n + dead);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  CHECK(rg_rows(db, c) == uint64_t(rg_n));
  CHECK(where(db, c, dead).first.rg_id != 0);
  CHECK(scan_rows(db, c).size() == size_t(rg_n));
  sm3::sealer_detach(db.cat);
}

namespace {

/* The rows tbl_size gives as sealed in table c, and its bytes. */
uint64_t sealed_rows(col_db_t &db, uint64_t c, uint64_t &disk, uint64_t &raw) {
  uint64_t mem = 0, sealed = UINT64_MAX;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_size(t, disk, mem, true, &raw, &sealed) == 0,
                  sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  return sealed;
}

} // namespace

// Verify tbl_size gives the rows of a table's row groups, which the
// host estimates a column store table's rows by.
// 1. A row store table has none, whatever its rows.
// 2. Load 2R + R/2 rows: 2R. The CG files count in disk, not in raw.
// 3. Insert R/2 rows, and seal: 3R.
// 4. Delete 30 rows of the first row group: 3R still; compact it:
//    3R - 30.
// 5. Roll back a load of R rows: no change.
// 6. Eliminate the second row group: 2R - 30.
// 7. TRUNCATE: none.
TEST_CASE("a table's size gives the rows of its row groups") {
  col_db_t db;
  db.begin();
  uint64_t r = make(db, "r", false);
  uint64_t c = make(db, "c", true);
  db.commit();
  uint64_t disk = 0, raw = 0;
  // 1. A row store table.
  insert_rows(db, r, 0, 10);
  CHECK(sealed_rows(db, r, disk, raw) == 0);
  // 2. The load.
  load_rows(db, c, 2 * rg_n + rg_n / 2);
  CHECK(sealed_rows(db, c, disk, raw) == uint64_t(2 * rg_n));
  CHECK(disk > raw);
  // 3. The seal.
  insert_rows(db, c, 3 * rg_n, 3 * rg_n + rg_n / 2);
  REQUIRE(seal(db.ss, c));
  CHECK(sealed_rows(db, c, disk, raw) == uint64_t(3 * rg_n));
  // 4. The deletes, then the compaction.
  rgv_t first = rgv(where(db, c, 100).first);
  delete_rows(db, c, 0, 30);
  CHECK(sealed_rows(db, c, disk, raw) == uint64_t(3 * rg_n));
  REQUIRE(compact(db.ss, c, first));
  CHECK(sealed_rows(db, c, disk, raw) == uint64_t(3 * rg_n - 30));
  // 5. The load rolled back.
  load_rows(db, c, rg_n, false);
  CHECK(sealed_rows(db, c, disk, raw) == uint64_t(3 * rg_n - 30));
  // 6. The elimination.
  REQUIRE(eliminate(db.ss, c, rgv(where(db, c, rg_n + 5).first)));
  CHECK(sealed_rows(db, c, disk, raw) == uint64_t(2 * rg_n - 30));
  // 7. TRUNCATE.
  db.begin();
  REQUIRE_MESSAGE(sm3::truncate_table(db.ss, c) == 0, sm1::errmsg());
  db.commit();
  CHECK(sealed_rows(db, c, disk, raw) == 0);
}

// Verify an update of a row group's rows counts their new versions
// in the delta store toward the seal (../COLSTORE.md §10.4), with
// row groups of 100 rows.
// 1. Load 100 rows: one row group. Attach a sealer.
// 2. Update every row by its name, and commit: 100 new versions in
//    the delta store, and the row group all dead.
// 3. The sealer seals the delta into a new row group of 100 rows,
//    and compacts the old one away.
TEST_CASE("an update of a row group's rows counts toward the seal") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The row group, and the sealer.
  load_rows(db, c, 100);
  std::vector<rgv_t> old = rg_ids(db, c);
  REQUIRE(old.size() == 1);
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  // 2. Update every row.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  std::vector<std::tuple<sm3::place_t, uint64_t, int32_t>> rows;
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
    rows.emplace_back(sm3::tbl_scan_place(scan), id, sm2::datum_to_int32(d[0]));
  }
  sm3::tbl_scanend(scan);
  REQUIRE(rows.size() == 100);
  for (auto [rg, x, a] : rows) {
    row_t r(a, "u");
    REQUIRE_MESSAGE(sm3::tbl_update_at(t, rg, x, r.d, r.null) == 0,
                    sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
  // 3. Sealed, and the old row group gone.
  sm3::sealer_wait_idle(db.cat);
  std::vector<rgv_t> now = rg_ids(db, c);
  REQUIRE(now.size() == 1);
  CHECK(now[0] != old[0]);
  CHECK(rg_rows(db, c) == 100);
  auto after = scan_rows(db, c);
  CHECK(after.size() == 100);
  CHECK(after[99] == "u");
  sm3::sealer_detach(db.cat);
}

namespace {

/* Change one byte, at offset at, of the file of c's home named name. */
void flip_byte(col_db_t &db, const std::string &name, size_t at) {
  for (const auto &e :
       std::filesystem::recursive_directory_iterator(db.path())) {
    if (e.is_regular_file() && e.path().filename() == name &&
        e.path().string().find("/colstore/") != std::string::npos) {
      std::fstream f(e.path(), std::ios::in | std::ios::out | std::ios::binary);
      REQUIRE(f.good());
      f.seekg(static_cast<std::streamoff>(at));
      char b = 0;
      f.read(&b, 1);
      b = static_cast<char>(b ^ 0x5a);
      f.seekp(static_cast<std::streamoff>(at));
      f.write(&b, 1);
      return;
    }
  }
  FAIL("no file " << name);
}

/* A scan of c's columns cols: 0 if it reads every row, else the error. */
int scan_error(col_db_t &db, uint64_t c, std::vector<uint8_t> cols) {
  db.begin(sm1::xctlevel_t::repeatable_read);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_columns(t, cols, {}, 0, UINT64_MAX, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  int rc;
  while ((rc = sm3::tbl_scannxt(scan, id, tuple)) == 0) {
  }
  int err = rc < 0 ? static_cast<int>(sm1::errnum()) : 0;
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  REQUIRE(sm3::abort(db.ss) == 0);
  return err;
}

} // namespace

// Verify that a changed byte in a CG file fails the scan that reads
// it with SM_ERR_CORRUPT, and not a scan of other columns
// (../COLSTORE.md §5.3), with row groups of 100 rows.
// 1. Load 100 rows whose b is 2,000 bytes: one row group.
// 2. Change a byte in b's CG file: a scan of a alone succeeds; a scan
//    of b fails.
// 3. Change a byte in a's CG file: a scan of a fails too.
TEST_CASE("a changed byte in a CG file fails the scan") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 100; i++) {
    row_t r(i, std::string(2000, static_cast<char>('a' + i % 26)));
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_load_add(l, r.d, r.null, id) == 0, sm1::errmsg());
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 1);
  const std::string rg =
      std::to_string(rgs[0].rg_id) + "." + std::to_string(rgs[0].ver);
  REQUIRE(scan_error(db, c, {}) == 0);
  // 2. b's CG.
  flip_byte(db, rg + ".1", 100);
  CHECK(scan_error(db, c, {true, false}) == 0);
  CHECK(scan_error(db, c, {}) == sm1::SM_ERR_CORRUPT);
  // 3. a's CG.
  flip_byte(db, rg + ".0", 10);
  CHECK(scan_error(db, c, {true, false}) == sm1::SM_ERR_CORRUPT);
}

namespace {

/* Update the row a of c by its _id alone to b = "u", in one transaction. */
void update_by_id(col_db_t &db, uint64_t c, int from, int to) {
  std::vector<uint64_t> ids;
  for (int a = from; a < to; a++) {
    ids.push_back(where(db, c, a).second);
  }
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int a = from; a < to; a++) {
    row_t r(a, "u");
    REQUIRE_MESSAGE(sm3::tbl_update(t, ids[a - from], r.d, r.null) == 0,
                    sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
}

} // namespace

// Verify a lookup by _id reads the CGs of the version that holds the
// row live alone: the _id filter passes over a version whose _id
// range holds the _id, and a dead copy's other CGs are not read
// (../COLSTORE.md §8), with row groups of 500 rows, whose _id
// filters are exact sets.
// 1. Load a = 0..499: RG 1.
// 2. Update a = 0..249, insert a = 500..749, and seal: RG 2, whose
//    _id range holds every _id of RG 1.
// 3. Update a = 250, insert a = 750..1,248, and seal: RG 3 holds
//    a = 250 live; RG 1 holds its dead copy.
// 4. Change a byte of RG 1's CGs of a and b, and of each of RG 2's.
// 5. Read a = 250 by its _id; delete it by its _id: both succeed.
TEST_CASE("a lookup by _id reads only the CGs it needs") {
  col_db_t db(500);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. RG 1.
  load_rows(db, c, 500);
  // 2. RG 2.
  update_by_id(db, c, 0, 250);
  insert_rows(db, c, 500, 750);
  REQUIRE(seal(db.ss, c));
  // 3. RG 3.
  update_by_id(db, c, 250, 251);
  insert_rows(db, c, 750, 1249);
  REQUIRE(seal(db.ss, c));
  std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 3);
  auto [at, id] = where(db, c, 250);
  REQUIRE(rgv(at) == rgs[2]);
  // 4. The CGs no lookup of a = 250 is to read.
  auto name = [](rgv_t v, const char *cg) {
    return std::to_string(v.rg_id) + "." + std::to_string(v.ver) + "." + cg;
  };
  flip_byte(db, name(rgs[0], "0"), 10);
  flip_byte(db, name(rgs[0], "1"), 10);
  flip_byte(db, name(rgs[1], "id"), 10);
  flip_byte(db, name(rgs[1], "0"), 10);
  flip_byte(db, name(rgs[1], "1"), 10);
  // 5. The read and the delete.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  std::string_view tuple;
  REQUIRE_MESSAGE(sm3::tbl_read(t, id, tuple) == 0, std::string(sm1::errmsg()));
  CHECK(decode(t, tuple) == std::pair<int32_t, std::string>(250, "u"));
  REQUIRE_MESSAGE(sm3::tbl_delete(t, id) == 0, std::string(sm1::errmsg()));
  CHECK(sm3::tbl_read(t, id, tuple) == 1);
  sm3::tbl_close(t);
  db.commit();
}

// Verify that a reader's FOR SHARE lock keeps a row from elimination,
// and not from RG compaction, which keeps the lock; and that a
// prepared writer keeps a row from RG compaction and from the seal,
// until they end, with row groups of 100 rows.
// 1. Load 100 rows: one row group. S2 locks a = 5 FOR SHARE:
//    elimination gives up; RG compaction writes version 1, and S2's
//    lock still holds a = 5 from a FOR UPDATE. S2 commits.
// 2. S2 deletes a = 6 and prepares: RG compaction gives up. COMMIT
//    PREPARED: RG compaction writes version 2, 99 rows.
// 3. Insert 100 rows into the delta store. S2 updates a = 1050 and
//    prepares: the seal finds 99 rows it can take, and seals none.
//    ROLLBACK PREPARED: the seal takes all 100.
TEST_CASE("a FOR SHARE lock and a prepared writer hold off RG compaction "
          "and the seal") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  load_rows(db, c, 100);
  rgv_t rg = rgv(where(db, c, 5).first);
  REQUIRE(rg.rg_id != 0);
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  sm1::session_t *s3 = db.open();
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s3, ss3) == 0);
  sm3::table_t *t2 = nullptr;
  // 1. FOR SHARE.
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IS, t2) == 0);
  uint64_t id5 = where(db, c, 5).second;
  REQUIRE(sm3::tbl_lock(t2, id5, sm1::SM_LOCKMODE_SH) == 0);
  CHECK_FALSE(eliminate(ss3, c, rg));
  CHECK(rgv(where(db, c, 5).first) == rg);
  CHECK(compact(ss3, c, rg));
  CHECK(rgv(where(db, c, 5).first) == rg + 1);
  {
    REQUIRE(sm3::begin(ss3, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t3 = nullptr;
    REQUIRE(sm3::tbl_open(ss3, c, sm1::SM_LOCKMODE_IX, t3) == 0);
    CHECK(sm3::tbl_trylock(t3, id5, sm1::SM_LOCKMODE_EX) == 1);
    sm3::tbl_close(t3);
    REQUIRE(sm3::commit(ss3) == 0);
  }
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  rg = rg + 1;
  // 2. A prepared delete.
  auto [rg6, id6] = where(db, c, 6);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  REQUIRE(sm3::tbl_delete_at(t2, rg6, id6) == 0);
  sm3::tbl_close(t2);
  REQUIRE_MESSAGE(sm3::prepare(ss2, "g1") == 0, sm1::errmsg());
  CHECK_FALSE(compact(ss3, c, {rg}));
  REQUIRE_MESSAGE(sm1::commit_prepared(db.s, "g1") == 0, sm1::errmsg());
  CHECK(compact(ss3, c, {rg}));
  CHECK(rgv(where(db, c, 5).first) == rg + 1);
  CHECK(scan_rows(db, c).size() == 99);
  // 3. A prepared update of a delta row.
  insert_rows(db, c, 1000, 1100);
  auto [rg0, id1050] = where(db, c, 1050);
  REQUIRE(rg0.rg_id == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  row_t r(1050, "p");
  REQUIRE(sm3::tbl_update_at(t2, {}, id1050, r.d, r.null) == 0);
  sm3::tbl_close(t2);
  REQUIRE_MESSAGE(sm3::prepare(ss2, "g2") == 0, sm1::errmsg());
  CHECK_FALSE(seal(ss3, c));
  CHECK(where(db, c, 1000).first.rg_id == 0);
  REQUIRE_MESSAGE(sm1::abort_prepared(db.s, "g2") == 0, sm1::errmsg());
  CHECK(seal(ss3, c));
  CHECK(where(db, c, 1000).first.rg_id != 0);
  CHECK(where(db, c, 1050).first.rg_id != 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify that a bulk load rolled back to a savepoint leaves no row,
// no row group and no file, and the transaction goes on, with row
// groups of 100 rows.
// 1. Begin, set a savepoint, and load 250 rows: two row groups and
//    50 rows in the delta store, with their files.
// 2. Roll back to the savepoint, insert one row, and commit.
// 3. One row, no row group, and no file.
TEST_CASE("a bulk load rolled back to a savepoint leaves nothing") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The load.
  db.begin();
  int depth = sm3::savepoint(db.ss);
  REQUIRE(depth >= 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 250; i++) {
    row_t r(i, "l");
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, r.d, r.null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  CHECK(colstore_files(db) > 0);
  // 2. Back to the savepoint.
  REQUIRE_MESSAGE(sm3::rollback(db.ss, depth) == 0, sm1::errmsg());
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r(7, "kept");
  uint64_t id = 0;
  REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 3. What is left.
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == 1);
  CHECK(rows[7] == "kept");
  CHECK(row_groups(db, c) == 0);
  CHECK(colstore_files(db) == 0);
}

namespace {

/* Every row of table oid, a to b, in ss's open transaction. */
std::map<int32_t, std::string> rows_in(sm3::session_t *ss, uint64_t oid) {
  std::map<int32_t, std::string> out;
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, oid, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  int rc;
  while ((rc = sm3::tbl_scannxt(scan, id, tuple)) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
    std::string_view bytes;
    REQUIRE(sm2::datum_bytes(&sm2::type_text, -1, d[1], bytes) == 0);
    int32_t a = sm2::datum_to_int32(d[0]);
    CHECK(out.count(a) == 0);
    out[a] = std::string(sm2::varlena_payload(bytes));
  }
  REQUIRE_MESSAGE(rc == 1, sm1::errmsg());
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  return out;
}

} // namespace

// Verify a column store table agrees with a row store table under one
// random workload, with seals and RG compactions between, for a scan
// at each step's end and for an old REPEATABLE READ snapshot, with row
// groups of 100 rows (../COLSTORE.md §15.3).
// 1. Make c, a column store table, and r, a row store table; attach a
//    sealer, which seals and compacts c as its commits queue them.
// 2. Run 1,500 steps, each in a transaction at READ COMMITTED or
//    REPEATABLE READ, at random: an insert, an update by _id, an
//    update by (rg_id, _id), or a delete, of the same row in both.
//    Now and then, seal or compact c by hand.
// 3. Every 50 steps, c, r and the model agree.
// 4. Now and then, S2 takes an RR snapshot and keeps the model as it
//    was; 40 steps on, S2 reads c and r: both are as kept.
TEST_CASE("a column store table agrees with a row store table") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  uint64_t r = make(db, "r", false);
  db.commit();
  // 1. The sealer.
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  sm1::session_t *s3 = db.open();
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s3, ss3) == 0);
  std::mt19937 rng(20261120);
  std::map<int32_t, std::string> model, kept;
  std::map<int32_t, std::pair<uint64_t, uint64_t>> ids; /* a: c's, r's */
  int next_a = 0, snap_at = -1;
  auto pick = [&]() {
    auto it = model.begin();
    std::advance(it, rng() % model.size());
    return it->first;
  };
  // 2. The steps.
  for (int step = 0; step < 1500; step++) {
    unsigned op = model.size() < 50 ? 0 : rng() % 10;
    db.begin(rng() % 2 ? sm1::xctlevel_t::repeatable_read
                       : sm1::xctlevel_t::read_committed);
    sm3::table_t *tc = nullptr, *tr = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, tc) == 0);
    REQUIRE(sm3::tbl_open(db.ss, r, sm1::SM_LOCKMODE_IX, tr) == 0);
    if (op < 4) {
      int32_t a = next_a++;
      row_t row(a, "i" + std::to_string(step));
      uint64_t idc = 0, idr = 0;
      REQUIRE(sm3::tbl_insert(tc, row.d, row.null, idc) == 0);
      REQUIRE(sm3::tbl_insert(tr, row.d, row.null, idr) == 0);
      ids[a] = {idc, idr};
      model[a] = "i" + std::to_string(step);
    } else if (op < 8) {
      int32_t a = pick();
      row_t row(a, "u" + std::to_string(step));
      if (op < 6) {
        REQUIRE_MESSAGE(sm3::tbl_update(tc, ids[a].first, row.d, row.null) == 0,
                        sm1::errmsg());
      } else {
        sm3::tbl_close(tc);
        sm3::tbl_close(tr);
        db.commit();
        auto [rg, id] = where(db, c, a);
        REQUIRE(id == ids[a].first);
        db.begin(sm1::xctlevel_t::read_committed);
        REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, tc) == 0);
        REQUIRE(sm3::tbl_open(db.ss, r, sm1::SM_LOCKMODE_IX, tr) == 0);
        REQUIRE_MESSAGE(sm3::tbl_update_at(tc, rg, id, row.d, row.null) == 0,
                        std::string(sm1::errmsg()));
      }
      REQUIRE(sm3::tbl_update(tr, ids[a].second, row.d, row.null) == 0);
      model[a] = "u" + std::to_string(step);
    } else {
      int32_t a = pick();
      REQUIRE_MESSAGE(sm3::tbl_delete(tc, ids[a].first) == 0, sm1::errmsg());
      REQUIRE(sm3::tbl_delete(tr, ids[a].second) == 0);
      model.erase(a);
      ids.erase(a);
    }
    sm3::tbl_close(tc);
    sm3::tbl_close(tr);
    db.commit();
    // By hand: a seal, or an RG compaction of one of c's row groups.
    // The sealer's jobs end first, so neither takes the other's rows.
    if (rng() % 25 == 0) {
      sm3::sealer_wait_idle(db.cat);
      seal(ss3, c);
    } else if (rng() % 25 == 0) {
      sm3::sealer_wait_idle(db.cat);
      std::vector<rgv_t> rgs = rg_ids(db, c);
      if (!rgs.empty()) {
        compact(ss3, c, {rgs[rng() % rgs.size()]});
      }
    }
    // 3. Agreement.
    if (step % 50 == 49) {
      sm3::sealer_wait_idle(db.cat);
      db.begin(sm1::xctlevel_t::repeatable_read);
      auto in_c = rows_in(db.ss, c);
      auto in_r = rows_in(db.ss, r);
      db.commit();
      REQUIRE(in_r == model);
      REQUIRE(in_c == model);
    }
    // 4. An old snapshot.
    if (snap_at < 0 && rng() % 60 == 0) {
      REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
      sm3::table_t *t = nullptr;
      REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IS, t) == 0);
      sm3::tbl_close(t);
      CHECK(rows_in(ss2, r) == model);
      kept = model;
      snap_at = step;
    } else if (snap_at >= 0 && step - snap_at >= 40) {
      CHECK(rows_in(ss2, c) == kept);
      CHECK(rows_in(ss2, r) == kept);
      REQUIRE(sm3::commit(ss2) == 0);
      snap_at = -1;
    }
  }
  if (snap_at >= 0) {
    REQUIRE(sm3::commit(ss2) == 0);
  }
  CHECK(rg_ids(db, c).size() > 1);
  sm3::sealer_detach(db.cat);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify ANALYZE's null fraction of a column store table is of its row
// groups' rows, and its row count of the delta store's too
// (../COLSTATS_PLAN.md §3.5), with row groups of 100 rows.
// 1. Load 1,000 rows, b null in every fourth: ten row groups.
// 2. Insert 50 rows into the delta store, b null in each.
// 3. ANALYZE at target 10: 1,050 rows live, and the 300 stored rows
//    sampled. a has no null; b's null fraction is about 1 in 4.
TEST_CASE("ANALYZE's null fraction is of the row groups' rows") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The row groups.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 1000; i++) {
    row_t r(i, "v");
    r.null[1] = i % 4 == 0;
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, r.d, r.null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  // 2. The delta store.
  for (int i = 1000; i < 1050; i++) {
    row_t r(i, "d");
    r.null[1] = true;
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(row_groups(db, c) == 10);
  // 3. ANALYZE.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  std::mt19937_64 rng(7);
  REQUIRE_MESSAGE(sm3::analyze_table(t, 10, rng) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  db.begin();
  std::shared_ptr<const sm3::stats_t> st;
  REQUIRE(sm3::cat_get_stats(db.ss, c, st) == 0);
  REQUIRE(st != nullptr);
  CHECK(st->live_rows == 1050.0);
  CHECK(st->rows_sampled == 300);
  REQUIRE(st->stats.size() == 2);
  CHECK(st->stats[0].null_frac == 0.0f);
  CHECK(std::abs(st->stats[1].null_frac - 0.25f) < 0.05f);
  db.commit();
}

namespace {

/* Whether a count from a sketch is near the true one: its error is 3%. */
bool near(double got, double want) {
  return got > 0.92 * want && got < 1.08 * want;
}

} // namespace

// Verify ANALYZE counts the distinct values of a clustered column of every
// row group, and of one that is not clustered, a value in many row groups
// once (dg issue 37).
// 1. Load 20,000 rows into 200 row groups of 100 rows, in three tables:
//    a = i / 10, ten values in each row group, ranges apart: 2,000
//    values; a = 9 (i / 100) + i % 100 / 10, the same, but a range
//    starts at the value the one before ends at: 1,801 values.
//    b = text of i * 7919 % 2000, in each row group: 2,000 values, in
//    every range.
// 2. ANALYZE at target 10: the sample is 3,000 of the 6,000 rows stored.
// 3. a has about 2,000 distinct values in the first table, and 1,801 in
//    the second: a sketch's error is about 3%.
// 4. b has about 2,000, not the 20,000 that its row groups' counts
//    sum to.
TEST_CASE("ANALYZE counts a clustered column's values") {
  col_db_t db(100);
  auto stats_of = [&](const char *name, auto a_of, auto b_of) {
    db.begin();
    uint64_t c = make(db, name, true);
    db.commit();
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    sm3::loader_t *l = nullptr;
    REQUIRE(sm3::tbl_load_open(t, l) == 0);
    for (int i = 0; i < 20000; i++) {
      row_t r(a_of(i), b_of(i));
      uint64_t id = 0;
      REQUIRE(sm3::tbl_load_add(l, r.d, r.null, id) == 0);
    }
    REQUIRE(sm3::tbl_load_close(l) == 0);
    sm3::tbl_close(t);
    db.commit();
    REQUIRE(row_groups(db, c) == 200);
    db.begin();
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    std::mt19937_64 rng(7);
    REQUIRE_MESSAGE(sm3::analyze_table(t, 10, rng) == 0, sm1::errmsg());
    sm3::tbl_close(t);
    db.commit();
    db.begin();
    std::shared_ptr<const sm3::stats_t> st;
    REQUIRE(sm3::cat_get_stats(db.ss, c, st) == 0);
    REQUIRE(st != nullptr);
    REQUIRE(st->stats.size() == 2);
    // A negative count is a fraction of the 20,000 rows.
    auto count = [](double d) { return d < 0 ? -d * 20000 : d; };
    std::pair<double, double> distinct{count(st->stats[0].distinct),
                                       count(st->stats[1].distinct)};
    db.commit();
    return distinct;
  };
  auto text_of = [](int i) { return std::to_string(i * 7919 % 2000); };
  // 1. and 2. The tables.
  auto apart = stats_of("apart", [](int i) { return i / 10; }, text_of);
  auto touch = stats_of(
      "touch", [](int i) { return 9 * (i / 100) + i % 100 / 10; }, text_of);
  // 3. a.
  CHECK(near(apart.first, 2000));
  CHECK(near(touch.first, 1801));
  // 4. b.
  CHECK(near(apart.second, 2000));
}

namespace {

/*
 * Load rows into the column store table oid by a bulk load, row i by
 * row_of(i, values, nulls), if rows is over 0, then ANALYZE it at target
 * and give the distinct count of its column at position report as the
 * planner reads it: a negative one is a fraction of the live rows.
 */
template <class F>
double analyzed_distinct(col_db_t &db, uint64_t oid, int rows, F row_of,
                         int32_t report = 1, int32_t target = 10) {
  sm3::table_t *t = nullptr;
  if (rows > 0) {
    db.begin();
    REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IX, t) == 0);
    sm3::loader_t *l = nullptr;
    REQUIRE(sm3::tbl_load_open(t, l) == 0);
    for (int i = 0; i < rows; i++) {
      sm2::datum_t d[4] = {};
      bool null[4] = {false, false, false, false};
      row_of(i, d, null);
      uint64_t id = 0;
      REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
    }
    REQUIRE(sm3::tbl_load_close(l) == 0);
    sm3::tbl_close(t);
    db.commit();
  }
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IS, t) == 0);
  std::mt19937_64 rng(7);
  REQUIRE_MESSAGE(sm3::analyze_table(t, target, rng) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  db.begin();
  std::shared_ptr<const sm3::stats_t> st;
  REQUIRE(sm3::cat_get_stats(db.ss, oid, st) == 0);
  REQUIRE(st != nullptr);
  double d = 0;
  for (const sm3::stat_t &stat : st->stats) {
    if (stat.position == report && !stat.has_index) {
      d = stat.distinct;
    }
  }
  const double live = st->live_rows;
  db.commit();
  return d < 0 ? -d * live : d;
}

} // namespace

// Verify a special value of a float column counts once, not once in each
// row group, in ANALYZE's distinct count (dg issue 49).
// 1. Load 100 row groups of 100 rows: in each, one finite value, NaN, +inf
//    and -inf, 25 rows each. The finite value of a row group is its own.
// 2. ANALYZE at target 10: the sample is 3,000 of the 10,000 rows.
// 3. The column has 103 distinct values, not the 400 that the row groups'
//    counts sum to.
TEST_CASE("ANALYZE counts NaN and the infinities once") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"v", sm2::type_float8.code, -1, false}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "special", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  const double inf = std::numeric_limits<double>::infinity();
  const double got =
      analyzed_distinct(db, c, 10000, [&](int i, sm2::datum_t *d, bool *) {
        const double v[4] = {static_cast<double>(i / 100), std::nan(""), inf,
                             -inf};
        d[0] = sm2::datum_from_int32(i);
        d[1] = sm2::datum_from_double(v[i % 4]);
      });
  CHECK(got == 103.0);
}

// Verify row groups whose ranges overlap do not add their values, in
// ANALYZE's distinct count (dg issue 50).
// 1. Load 100 row groups of 100 rows. In each of the first five, the same
//    100 values; in each of the other 95, one value of its own, past them.
// 2. ANALYZE at target 10: the sample is 3,000 of the 10,000 rows.
// 3. The column has about 195 distinct values, not the 595 that the counts
//    sum to.
TEST_CASE("ANALYZE does not add the values of overlapping row groups") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"b", sm2::type_int4.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "overlap", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  const double got =
      analyzed_distinct(db, c, 10000, [](int i, sm2::datum_t *d, bool *) {
        const int rg = i / 100;
        d[0] = sm2::datum_from_int32(i);
        d[1] = sm2::datum_from_int32(rg < 5 ? i % 100 : 1000 + rg);
      });
  CHECK(near(got, 195));
}

// Verify ANALYZE finds a column's sketch when a column before it was
// dropped, so that its position is not its place (dg issue 51).
// 1. Make a table of three columns, drop the middle one, and load 200
//    row groups of 100 rows, the last column i / 10: 2,000 values.
// 2. ANALYZE at target 10.
// 3. The last column has about 2,000 distinct values.
TEST_CASE("ANALYZE finds a column's sketch after a dropped column") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"x", sm2::type_int4.code, -1, false},
                                          {"b", sm2::type_int4.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "dropped", cols, c,
                            {.column_store = true}) == 0);
  REQUIRE_MESSAGE(sm3::drop_column(db.ss, c, "x") == 0, sm1::errmsg());
  db.commit();
  const double got = analyzed_distinct(
      db, c, 20000,
      [](int i, sm2::datum_t *d, bool *null) {
        d[0] = sm2::datum_from_int32(i);
        null[1] = true;
        d[2] = sm2::datum_from_int32(i / 10);
      },
      2);
  CHECK(near(got, 2000));
}

// Verify a row budget that covers the table still takes the distinct count
// from the sketches, as the row groups store fewer rows (dg issue 56).
// 1. Load 200 row groups of 100 rows, the second column i / 10: 2,000
//    values, ten in each row group.
// 2. ANALYZE at target 70: 21,000 rows are wanted, more than the 20,000
//    there are, but the row groups store 6,000.
// 3. The column has about 2,000 distinct values.
TEST_CASE("ANALYZE of a row budget over the table counts every row group") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"b", sm2::type_int4.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "budget", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  const double got = analyzed_distinct(
      db, c, 20000,
      [](int i, sm2::datum_t *d, bool *) {
        d[0] = sm2::datum_from_int32(i);
        d[1] = sm2::datum_from_int32(i / 10);
      },
      1, 70);
  CHECK(near(got, 2000));
}

// Verify the values of deleted rows leave the distinct count when their
// row group is compacted, and not before (../COLSTATS_PLAN.md §4).
// 1. Load 120 row groups of 100 rows: in each, ten rows of the values 1
//    to 10, then ninety rows of 0.
// 2. Delete the ten rows of each row group that are not 0: a tenth is dead,
//    under the fifth at which a row group is compacted.
// 3. ANALYZE at target 10: about 11 distinct values, of which 10 are gone.
// 4. Compact every row group, and ANALYZE: 1 distinct value.
TEST_CASE("ANALYZE's count leaves out deleted values after a compaction") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"b", sm2::type_int4.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "deleted", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The row groups: the load, with no ANALYZE yet.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 12000; i++) {
    sm2::datum_t d[2] = {sm2::datum_from_int32(i),
                         sm2::datum_from_int32(i % 100 < 10 ? i % 100 + 1 : 0)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. The deletes, ten from each row group, the first rows loaded.
  const std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 120);
  for (const rgv_t &rg : rgs) {
    delete_in(db, c, rg, 10);
  }
  // 3. ANALYZE; the rows are in, so a load of none.
  auto none = [](int, sm2::datum_t *, bool *) {};
  const double before = analyzed_distinct(db, c, 0, none, 1);
  CHECK(before > 1.0);
  CHECK(before < 13.0);
  // 4. The compactions.
  for (const rgv_t &rg : rgs) {
    REQUIRE(compact(db.ss, c, rg));
  }
  CHECK(analyzed_distinct(db, c, 0, none, 1) == 1.0);
}

// Verify a delete that leaves a row group's value alive does not drop it
// from the distinct count (dg issue 59).
// 1. Load 200 row groups of 100 rows, each of its own value of b: b = i / 100.
// 2. Delete one row of each row group: it has 99 live rows of the one value.
// 3. ANALYZE at target 10.
// 4. The column has about 200 distinct values.
TEST_CASE("ANALYZE's count keeps a value a delete leaves") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"b", sm2::type_int4.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "one_left", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The row groups: the load, with no ANALYZE yet.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 20000; i++) {
    sm2::datum_t d[2] = {sm2::datum_from_int32(i),
                         sm2::datum_from_int32(i / 100)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. The deletes, one from each row group.
  const std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 200);
  for (const rgv_t &rg : rgs) {
    delete_in(db, c, rg, 1);
  }
  // 3. and 4. ANALYZE; the rows are in, so a load of none.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1);
  CHECK(near(got, 200));
}

// Verify a row group whose range is stale does not hide the ranges it spans
// from the distinct count (dg issue 64).
// 1. Load 201 row groups of 100 rows. The first has 50 rows of the value 0
//    and 50 of the value 201. Row group k, 1 to 200, has the value k.
// 2. Delete the 50 rows of 0: the first row group's range, 0 to 201, spans
//    every other one's, and its one live value is 201.
// 3. ANALYZE at target 10.
// 4. The column has about 200 distinct values.
TEST_CASE("ANALYZE's count is not hidden by a stale range") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"b", sm2::type_int4.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "stale", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The row groups: the load, with no ANALYZE yet.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 20100; i++) {
    const int v = i < 50 ? 0 : i < 100 ? 201 : i / 100;
    sm2::datum_t d[2] = {sm2::datum_from_int32(i), sm2::datum_from_int32(v)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. The deletes: the first row group's first 50 rows.
  const std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 201);
  delete_in(db, c, rgs[0], 50);
  // 3. and 4. ANALYZE; the rows are in, so a load of none.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1);
  CHECK(near(got, 201));
}

// Verify a delete from each row group does not drop the count of a float
// column that has NaN and the infinities in each (dg issue 65).
// 1. Load 300 row groups of 100 rows. Row i of a float8 column is, in turn,
//    the row group's number, NaN, infinity and minus infinity.
// 2. Delete the first row of each row group: a row of its number.
// 3. ANALYZE at target 10.
// 4. The column has about 303 distinct values, 300 numbers and 3 more.
TEST_CASE("ANALYZE's count keeps a float after a delete") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"b", sm2::type_float8.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "floats", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The row groups: the load, with no ANALYZE yet.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  const double kinds[3] = {std::nan(""), INFINITY, -INFINITY};
  for (int i = 0; i < 30000; i++) {
    const double v = i % 4 == 0 ? i / 100 : kinds[i % 4 - 1];
    sm2::datum_t d[2] = {sm2::datum_from_int32(i), sm2::datum_from_double(v)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. The deletes: the first row of each row group.
  const std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 300);
  for (const rgv_t &rg : rgs) {
    delete_in(db, c, rg, 1);
  }
  // 3. and 4. ANALYZE; the rows are in, so a load of none.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1);
  CHECK(near(got, 303));
}

// Verify the row groups with a dead row and those with none add up, where
// their values are apart (dg issue 66).
// 1. Load 200 row groups of 100 rows, each of its own value of b.
// 2. Delete one row of every other row group: its range is stale, and
//    covers its one value only.
// 3. ANALYZE at target 10.
// 4. The column has about 200 distinct values, 100 from the row groups with
//    none dead and 100 from the others.
TEST_CASE("ANALYZE's count adds stale and fresh ranges") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"b", sm2::type_int4.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "halves", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The row groups: the load, with no ANALYZE yet.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 20000; i++) {
    sm2::datum_t d[2] = {sm2::datum_from_int32(i),
                         sm2::datum_from_int32(i / 100)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. The deletes: one row of every other row group.
  const std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 200);
  for (size_t i = 0; i < rgs.size(); i += 2) {
    delete_in(db, c, rgs[i], 1);
  }
  // 3. and 4. ANALYZE; the rows are in, so a load of none.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1);
  CHECK(near(got, 201));
}

// Verify failed prepares leave one function on the transaction, and a
// rollback past it leaves none (dg issue 67).
// 1. Attach a sealer. Insert 100 rows, and prepare with an empty gid 50
//    times: each fails. The transaction has one function for the counts,
//    as sm1 counts them.
// 2. Prepare as "ok", and COMMIT PREPARED: the 100 rows are sealed.
// 3. Set a savepoint, insert 40 rows and fail a prepare: a function is on
//    the transaction. Roll back to the savepoint, which drops it.
// 4. Insert 100 rows more, prepare and COMMIT PREPARED: the function of
//    this prepare is there, and the 100 are sealed.
TEST_CASE("failed prepares leave one function on the transaction") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  sm3::session_t *ss = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss) == 0);
  auto insert = [&](int from, int to) {
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    for (int i = from; i < to; i++) {
      row_t r(i, "p");
      uint64_t id = 0;
      REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
    }
    sm3::tbl_close(t);
  };
  // 1. The failed prepares.
  REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
  insert(0, 100);
  for (int i = 0; i < 50; i++) {
    CHECK(sm3::prepare(ss, "") == -1);
  }
  // The session holds the counts, and so does the one function on the
  // transaction, for a prepare: two. Each function more would hold them.
  CHECK(ss->prepare_held.use_count() == 2);
  // The transaction has one function, not one for each prepare: a retry
  // that registers a function with a vector of its own leaves that vector
  // with one owner, so the count above stays at two (dg issue 83).
  CHECK(sm1::on_commit_count(ss->sm1) == 1);
  // 2. The prepare that works.
  REQUIRE_MESSAGE(sm3::prepare(ss, "ok") == 0, sm1::errmsg());
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "ok") == 0, sm1::errmsg());
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  // 3. A function that a rollback drops.
  REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
  const int mark = sm3::savepoint(ss);
  REQUIRE(mark > 0);
  insert(200, 240);
  CHECK(sm3::prepare(ss, "") == -1);
  REQUIRE_MESSAGE(sm3::rollback(ss, mark) == 0, sm1::errmsg());
  // 4. The prepare after it.
  insert(300, 400);
  REQUIRE_MESSAGE(sm3::prepare(ss, "again") == 0, sm1::errmsg());
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "again") == 0, sm1::errmsg());
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 2);
  sm3::sealer_detach(db.cat);
  sm3::session_close(ss);
}

// Verify a prepare that sm1 refuses, as the session has prepared already,
// leaves the counts of the first (dg issue 74).
// 1. Attach a sealer. Insert 100 rows, a row group's worth, and prepare as
//    "first".
// 2. Prepare again, as "second": sm1 refuses it.
// 3. COMMIT PREPARED "first" from another session: its 100 rows count, and
//    are sealed.
TEST_CASE("a second prepare leaves the counts of the first") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  sm3::session_t *ss = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss) == 0);
  // 1. The first.
  REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int i = 0; i < 100; i++) {
    row_t r(i, "p");
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  REQUIRE_MESSAGE(sm3::prepare(ss, "first") == 0, sm1::errmsg());
  // 2. The second.
  CHECK(sm3::prepare(ss, "second") == -1);
  // 3. The commit.
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "first") == 0, sm1::errmsg());
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
  sm3::session_close(ss);
}

// Verify a column of NaN and infinity only has both counted (dg issue 72).
// 1. Load 300 row groups of 100 rows of a float8 column: NaN in the second
//    row group, infinity in the others.
// 2. Delete the first row of each row group.
// 3. ANALYZE at target 10.
// 4. The column has 2 distinct values.
TEST_CASE("ANALYZE's count has NaN and infinity alone") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"b", sm2::type_float8.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "specials", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The row groups: the load, with no ANALYZE yet.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 30000; i++) {
    sm2::datum_t d[2] = {
        sm2::datum_from_int32(i),
        sm2::datum_from_double(i / 100 == 1 ? std::nan("") : INFINITY)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. The deletes: the first row of each row group.
  const std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 300);
  for (const rgv_t &rg : rgs) {
    delete_in(db, c, rg, 1);
  }
  // 3. and 4. ANALYZE; the rows are in, so a load of none.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1);
  CHECK(got == 2.0);
}

// Verify a wide range of a row group with no dead row does not hide the
// stale ranges it spans (dg issue 73).
// 1. Load 201 row groups of 100 rows. The first has 50 rows of the value 0
//    and 50 of the value 201. Row group k, 1 to 200, has the value k.
// 2. Delete one row of each of the 200: their ranges are stale.
// 3. ANALYZE at target 10.
// 4. The column has about 202 distinct values.
TEST_CASE("ANALYZE's count is not hidden by a wide range") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"b", sm2::type_int4.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "wide", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The row groups: the load, with no ANALYZE yet.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 20100; i++) {
    const int v = i < 50 ? 0 : i < 100 ? 201 : i / 100;
    sm2::datum_t d[2] = {sm2::datum_from_int32(i), sm2::datum_from_int32(v)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. The deletes: one row of each of the 200 row groups.
  const std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 201);
  for (size_t i = 1; i < rgs.size(); i++) {
    delete_in(db, c, rgs[i], 1);
  }
  // 3. and 4. ANALYZE; the rows are in, so a load of none.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1);
  CHECK(near(got, 201));
}

// Verify a stale wide range does not hide the stale ranges it spans when
// every row group has a delete (dg issue 64).
// 1. Load 201 row groups as the test of dg issue 73 does.
// 2. Delete the 50 rows of 0 from the first, and one row of each other.
// 3. ANALYZE at target 10.
// 4. The column has about 201 distinct values.
TEST_CASE("ANALYZE's count is not hidden when all are stale") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"b", sm2::type_int4.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "allstale", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The row groups.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 20100; i++) {
    const int v = i < 50 ? 0 : i < 100 ? 201 : i / 100;
    sm2::datum_t d[2] = {sm2::datum_from_int32(i), sm2::datum_from_int32(v)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. The deletes.
  const std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 201);
  delete_in(db, c, rgs[0], 50);
  for (size_t i = 1; i < rgs.size(); i++) {
    delete_in(db, c, rgs[i], 1);
  }
  // 3. and 4. ANALYZE.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1);
  CHECK(near(got, 201));
}

// Verify a float column's wide stale range does not hide the stale ranges
// it spans (dg issue 64).
// 1. Load 201 row groups of 100 rows of a float8 column. The first has 49
//    rows of 0, 49 of 201 and 2 of NaN; row group k, 1 to 200, has k.
// 2. Delete the 49 zeros of the first row group, and one row of each other.
// 3. ANALYZE at target 10.
// 4. The column has about 202 distinct values.
TEST_CASE("ANALYZE's count is not hidden by a float range") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"b", sm2::type_float8.code, -1, true}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "fwide", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The row groups.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 20100; i++) {
    const double v = i < 49    ? 0
                     : i < 98  ? 201
                     : i < 100 ? std::nan("")
                               : i / 100;
    sm2::datum_t d[2] = {sm2::datum_from_int32(i), sm2::datum_from_double(v)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. The deletes.
  const std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 201);
  delete_in(db, c, rgs[0], 49);
  for (size_t i = 1; i < rgs.size(); i++) {
    delete_in(db, c, rgs[i], 1);
  }
  // 3. and 4. ANALYZE.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1);
  CHECK(near(got, 201));
}

namespace {

/* Load rows into the column store table oid by a bulk load, row i by row_of(i,
 * d, null). */
template <class F>
void load_by(col_db_t &db, uint64_t oid, int rows, F row_of) {
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < rows; i++) {
    sm2::datum_t d[4] = {};
    bool null[4] = {false, false, false, false};
    row_of(i, d, null);
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
}

/* Delete each row of oid whose int4 first column dead says yes to. */
template <class F> void delete_if(col_db_t &db, uint64_t oid, F dead) {
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IX, t) == 0);
  std::vector<std::pair<sm3::place_t, uint64_t>> doomed;
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    sm2::datum_t d;
    bool null;
    REQUIRE(sm2::tup_decode(sm3::tbl_def(t).desc, tuple, 0, d, null) == 0);
    if (dead(sm2::datum_to_int32(d))) {
      doomed.push_back({sm3::tbl_scan_place(scan), id});
    }
  }
  sm3::tbl_scanend(scan);
  for (const auto &[at, gone] : doomed) {
    REQUIRE_MESSAGE(sm3::tbl_delete_at(t, at, gone) == 0, sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
}

/* The sample of oid at target, 10 by default, seed 7. */
sm3::sample_t sample_of(col_db_t &db, uint64_t oid, int32_t target = 10) {
  db.begin(sm1::xctlevel_t::repeatable_read);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IS, t) == 0);
  std::mt19937_64 rng(7);
  sm3::sample_t s;
  REQUIRE_MESSAGE(sm3::sample_table(t, target, rng, s) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  return s;
}

/* Make the column store table name (a int4, b of type code) in public. */
uint64_t make_ab(col_db_t &db, const char *name, uint8_t code,
                 std::optional<uint64_t> collation = std::nullopt) {
  std::vector<sm3::column_spec_t> cols = {{"a", sm2::type_int4.code, -1, true},
                                          {"b", code, -1, false}};
  uint64_t oid = 0;
  db.begin();
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, name, cols, oid,
                            {.column_store = true}) == 0);
  // A column takes its collation in the table's record.
  if (collation) {
    sm3::table_rec_t rec;
    REQUIRE(sm3::cat_get_table_rec(db.ss, oid, rec) == 0);
    rec.columns[1].collation = collation;
    REQUIRE_MESSAGE(sm3::cat_put_table(db.ss, oid, rec) == 0, sm1::errmsg());
  }
  db.commit();
  return oid;
}

} // namespace

// Verify ANALYZE counts a skewed column's values from the sketches of every
// row group (dg issue 53).
// 1. Load b = 0 in every even row and b = i in each odd one, into 90
//    row groups of 100 rows, and into 300.
// 2. ANALYZE at target 10. The sample's count, by Duj1, is far below.
// 3. The counts are about the true ones, 4,501 and 15,001.
TEST_CASE("ANALYZE's sketch counts a skewed column's values") {
  col_db_t db(100);
  auto skewed = [](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_int64(i % 2 == 0 ? 0 : i);
  };
  uint64_t few = make_ab(db, "few", sm2::type_int8.code);
  load_by(db, few, 9000, skewed);
  CHECK(near(analyzed_distinct(db, few, 0, skewed), 4501));
  uint64_t many = make_ab(db, "many", sm2::type_int8.code);
  load_by(db, many, 30000, skewed);
  CHECK(near(analyzed_distinct(db, many, 0, skewed), 15001));
}

// Verify a column whose values all repeat keeps its count though the
// sample sees no value twice, which alone would call the column unique (dg
// issue 68).
// 1. Load b = i * 7919 % 50,000 into 100 row groups of 1,000 rows:
//    50,000 values, two rows each.
// 2. Find a seed whose sample at target 1, 300 of the rows stored, sees no
//    value twice.
// 3. ANALYZE at target 1 with that seed: the count is the sketch's,
//    about 50,000, not 100,000.
TEST_CASE("ANALYZE's sketch of every row counts values the sample saw once") {
  col_db_t db(1000);
  uint64_t c = make_ab(db, "pairs", sm2::type_int4.code);
  // 1.
  load_by(db, c, 100000, [](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_int32(int32_t(int64_t(i) * 7919 % 50000));
  });
  REQUIRE(row_groups(db, c) == 100);
  // 2.
  db.begin(sm1::xctlevel_t::repeatable_read);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  uint64_t seed = 0;
  for (uint64_t k = 1; 0 == seed && k <= 20; k++) {
    std::mt19937_64 rng(k);
    sm3::sample_t s;
    REQUIRE(sm3::sample_table(t, 1, rng, s) == 0);
    std::set<int32_t> seen;
    for (const sm3::sample_row_t &row : s.rows) {
      seen.insert(stored_int4(row.tuple, 1));
    }
    if (seen.size() == s.rows.size()) {
      seed = k;
    }
  }
  REQUIRE(0 != seed);
  // 3.
  std::mt19937_64 rng(seed);
  REQUIRE_MESSAGE(sm3::analyze_table(t, 1, rng) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  db.begin();
  std::shared_ptr<const sm3::stats_t> st;
  REQUIRE(sm3::cat_get_stats(db.ss, c, st) == 0);
  REQUIRE(st != nullptr);
  REQUIRE(st->stats.size() == 2);
  const double d = st->stats[1].distinct;
  const double got = d < 0 ? -d * st->live_rows : d;
  db.commit();
  CHECK(near(got, 50000));
}

// Verify a sketch leaves out the values that only deleted rows of a
// dictionary CG have, once the row group is compacted.
// 1. Load 150 row groups of 100 rows: b = 2k in 90 rows of row group
//    k, and 2k + 1 in the other 10, a dictionary of two.
// 2. The sketch counts about 300 values.
// 3. Delete the rows of b = 2k + 1, and compact each row group: the sketch
//    counts about 150.
TEST_CASE("ANALYZE's sketch leaves out a dictionary's deleted values") {
  col_db_t db(100);
  uint64_t c = make_ab(db, "dict", sm2::type_int4.code);
  // 1.
  load_by(db, c, 15000, [](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_int32(2 * (i / 100) + (i % 10 == 0));
  });
  REQUIRE(row_groups(db, c) == 150);
  // 2.
  sm3::sample_t s = sample_of(db, c);
  REQUIRE(s.sketch.size() == 2);
  CHECK(near(s.sketch[1], 300));
  // 3.
  delete_if(db, c, [](int32_t a) { return a % 10 == 0; });
  for (const rgv_t &rg : rg_ids(db, c)) {
    REQUIRE(compact(db.ss, c, rg));
  }
  s = sample_of(db, c);
  REQUIRE(s.sketch.size() == 2);
  CHECK(near(s.sketch[1], 150));
}

// Verify a sketch counts the values its type calls equal once: a float's
// -0 and 0, and its NaNs, whatever their bits.
// 1. Load 150 row groups of 100 rows: row group k has 1000 + k, 0, -0,
//    and a NaN of its own bits.
// 2. The sketch counts about 152 values: 150 of their own, 0 and NaN.
//    Bytes would count about 302.
TEST_CASE("ANALYZE's sketch counts -0 and 0, and every NaN, once") {
  col_db_t db(100);
  uint64_t c = make_ab(db, "floats", sm2::type_float8.code);
  // 1.
  load_by(db, c, 15000, [](int i, sm2::datum_t *d, bool *) {
    const int k = i / 100;
    uint64_t bits = 0x7ff8000000000000ull | uint64_t(k + 1);
    double nan;
    memcpy(&nan, &bits, 8);
    const double v[4] = {1000.0 + k, 0.0, -0.0, nan};
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_double(v[i % 4]);
  });
  // 2.
  sm3::sample_t s = sample_of(db, c);
  REQUIRE(s.sketch.size() == 2);
  CHECK(near(s.sketch[1], 152));
}

// Verify a sketch counts the strings a non-deterministic collation calls
// equal once.
// 1. Load 150 row groups of 100 rows under a case-blind collation: row
//    group k has "v" k and "V" k.
// 2. The sketch counts about 150 values, not 300.
TEST_CASE("ANALYZE's sketch counts strings a collation calls equal once") {
  col_db_t db(100);
  uint64_t ci = 0;
  db.begin();
  REQUIRE(sm3::create_collation(db.ss, sm3::nsp_public, "ci", "und-u-ks-level2",
                                false, ci) == 0);
  db.commit();
  uint64_t c = make_ab(db, "strings", sm2::type_text.code, ci);
  // 1.
  std::vector<std::string> texts;
  for (int k = 0; k < 150; k++) {
    texts.push_back(sm2::make_varlena("v" + std::to_string(k)));
    texts.push_back(sm2::make_varlena("V" + std::to_string(k)));
  }
  load_by(db, c, 15000, [&](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_ptr(texts[2 * (i / 100) + i % 2].data());
  });
  // 2.
  sm3::sample_t s = sample_of(db, c);
  REQUIRE(s.sketch.size() == 2);
  CHECK(near(s.sketch[1], 150));
}

// Verify a sketch counts a column added since a row group was made by
// its missing value, and that of a row group made since by its own; and
// that a row the older row groups store has the missing value.
// 1. Load 150 row groups of 100 rows, then add z int8 with a missing
//    value of -7.
// 2. Load a row group with z = 5.
// 3. The sketch counts z's 2 values.
// 4. ANALYZE: z has no null, 2 values, and -7 is the most common.
TEST_CASE("ANALYZE's sketch counts an added column's missing value") {
  col_db_t db(100);
  uint64_t c = make_ab(db, "added", sm2::type_int4.code);
  // 1.
  load_by(db, c, 15000, [](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_int32(i);
  });
  const int64_t v = -7;
  const std::string missing(reinterpret_cast<const char *>(&v), sizeof(v));
  db.begin();
  REQUIRE_MESSAGE(sm3::add_column(db.ss, c,
                                  {"z", sm2::type_int8.code, -1, false},
                                  std::string_view(missing)) == 0,
                  sm1::errmsg());
  db.commit();
  // 2.
  load_by(db, c, 100, [](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(20000 + i);
    d[1] = sm2::datum_from_int32(i);
    d[2] = sm2::datum_from_int64(5);
  });
  REQUIRE(row_groups(db, c) == 151);
  // 3.
  sm3::sample_t s = sample_of(db, c);
  REQUIRE(s.sketch.size() == 3);
  CHECK(s.sketch[2] > 1.5);
  CHECK(s.sketch[2] < 2.5);
  // 4.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  std::mt19937_64 rng(7);
  REQUIRE_MESSAGE(sm3::analyze_table(t, 10, rng) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  db.begin();
  std::shared_ptr<const sm3::stats_t> st;
  REQUIRE(sm3::cat_get_stats(db.ss, c, st) == 0);
  REQUIRE(st != nullptr);
  const sm3::stat_t *z = nullptr;
  for (const sm3::stat_t &stat : st->stats) {
    z = 2 == stat.position ? &stat : z;
  }
  REQUIRE(z != nullptr);
  CHECK(z->null_frac == 0);
  CHECK(z->distinct == 2);
  REQUIRE(z->mcv.size() == 2);
  CHECK(z->mcv[0] == missing);
  db.commit();
}

// Verify equal annexed values count once, and not once a copy, though each
// copy has an annex pointer of its own: a sketch takes the hash of the
// value (dg issue 86).
// 1. Load 30 row groups of 1,000 rows of one short string, but for 40 rows
//    of the first, which have one string of 3,000 bytes, annexed.
// 2. The sample at target 1, seed 7, keeps none of the 40.
// 3. ANALYZE at target 1, seed 7, counts the 2 values, not 41.
TEST_CASE("ANALYZE's sketch counts equal annexed values once") {
  col_db_t db(1000);
  uint64_t c = make_ab(db, "annexed", sm2::type_text.code);
  // 1.
  const std::string brief = sm2::make_varlena("brief");
  const std::string wide = sm2::make_varlena(std::string(3000, 'w'));
  auto is_wide = [](int i) { return i < 1000 && 3 == i % 25; };
  load_by(db, c, 30000, [&](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_ptr((is_wide(i) ? wide : brief).data());
  });
  REQUIRE(row_groups(db, c) == 30);
  // 2. Every row the sample keeps is as long as a brief one.
  const sm3::sample_t s = sample_of(db, c, 1);
  REQUIRE(s.rows.size() > 0);
  for (const sm3::sample_row_t &row : s.rows) {
    REQUIRE(row.tuple.size() == s.rows[0].tuple.size());
  }
  // 3.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1, 1);
  CHECK(got == 2);
}

// Verify a sketch of every row keeps a rare value the sample does not see,
// though the count it knows is close (dg issue 87).
// 1. Load 30 row groups of 1,000 rows: b = 10 (i % 12) in the last 29, and
//    0 in the first, but for its first row, which has 999. No two of the 13
//    values share a register: a sketch counts two that do as one.
// 2. The sample at target 10, seed 7, does not keep b = 999.
// 3. ANALYZE at target 10, seed 7, counts the 13 values, not 12.
TEST_CASE("ANALYZE's sketch of every row keeps a rare value") {
  col_db_t db(1000);
  uint64_t c = make_ab(db, "rare", sm2::type_int4.code);
  // 1.
  load_by(db, c, 30000, [](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_int32(i >= 1000 ? 10 * (i % 12) : 0 == i ? 999 : 0);
  });
  REQUIRE(row_groups(db, c) == 30);
  // 2.
  const sm3::sample_t s = sample_of(db, c);
  for (const sm3::sample_row_t &row : s.rows) {
    REQUIRE(stored_int4(row.tuple, 1) != 999);
  }
  // 3.
  const double got =
      analyzed_distinct(db, c, 0, [](int, sm2::datum_t *, bool *) {}, 1);
  CHECK(got == 13);
}

// Verify a bulk load of rows too wide for one tuple, each value in place,
// stores them for ANALYZE, which samples them (dg issue 99).
// 1. Make a column store table of 40 text columns, and load 32 rows of
//    1,800 bytes in each column: 72,000 bytes a row, past a tuple's 65,535.
//    Each value fits in a CG, under col_max_value.
// 2. The load commits: 2 row groups full by their bytes of 1,000,000, and
//    the delta store.
// 3. ANALYZE: 32 rows, and each column's width is 1,800 bytes and more.
TEST_CASE("a bulk load of rows too wide for a tuple stores them for ANALYZE") {
  // TOAST on, as digres has it: the rows past the last row group go into
  // the delta store, which moves their long values out of line.
  col_db_t db(0, true);
  // About 13 rows fill a row group, as in a debug build of digres.
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 1000000) == 0);
  // 1. The table.
  std::vector<sm3::column_spec_t> cols;
  for (int c = 0; c < 40; c++) {
    cols.push_back({"c" + std::to_string(c), sm2::type_text.code, -1, false});
  }
  uint64_t oid = 0;
  db.begin();
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "wide", cols, oid,
                            {.column_store = true}) == 0);
  db.commit();
  // 2. The load.
  std::vector<std::string> v;
  for (int r = 0; r < 32; r++) {
    v.push_back(sm2::make_varlena(std::string(1800, char('a' + r % 26))));
  }
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int r = 0; r < 32; r++) {
    std::vector<sm2::datum_t> d(40, sm2::datum_from_ptr(v[r].data()));
    bool null[40] = {};
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_load_add(l, d, null, id) == 0, sm1::errmsg());
  }
  REQUIRE_MESSAGE(sm3::tbl_load_close(l) == 0, std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(row_groups(db, oid) == 2);
  // 3. ANALYZE.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IS, t) == 0);
  std::mt19937_64 rng(7);
  REQUIRE_MESSAGE(sm3::analyze_table(t, 10, rng) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  db.begin();
  std::shared_ptr<const sm3::stats_t> st;
  REQUIRE(sm3::cat_get_stats(db.ss, oid, st) == 0);
  REQUIRE(st != nullptr);
  CHECK(st->live_rows == 32.0);
  CHECK(st->stats.size() == 40);
  for (const sm3::stat_t &stat : st->stats) {
    CHECK(stat.width >= 1800);
  }
  db.commit();
}

// Verify a row of a row group too wide for one tuple is read, written and
// locked by its _id, as any other (dg issue 114).
// 1. Load 32 rows of 40 text columns of 1,800 bytes, 72,000 bytes a row, as
//    the test above: 2 row groups, and the delta store.
// 2. Read two rows, into two pins: each gives its own values, by
//    pin_deform, pin_deform_cols and pin_decode, while the other is held.
//    pin_tuple of one fails, and leaves the row pinned.
// 3. Copy a scan's row (pin_copy): it stays after the scan has moved on and
//    ended. A copy of a delta store's row does too, by its bytes. A stale
//    ref is not copied.
// 4. At READ COMMITTED, lock a row and read its newest version.
// 5. Delete a row: it is handed back. A second delete finds none.
// 6. Update a row with its own values but one, and delete one by its place.
// 7. A row too wide is not read as bytes: the read with no pin fails.
// 8. The table holds two rows less, and the row updated.
// 9. Update rows 7 to 19 with their own values, and seal them: their newest
//    versions are in a new row group, as wide. A delete of row 7 at its old
//    place, at READ COMMITTED, is told that the row was updated.
TEST_CASE("a row too wide for a tuple is written in its row group") {
  col_db_t db(0, true);
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 1000000) == 0);
  // 1. The rows: column c of row r is the letter r + c, its first bytes r.
  constexpr int n = 40;
  std::vector<sm3::column_spec_t> cols;
  for (int c = 0; c < n; c++) {
    cols.push_back({"c" + std::to_string(c), sm2::type_text.code, -1, false});
  }
  auto value = [](int r, int c) {
    std::string v = std::to_string(r) + "." + std::to_string(c) + ".";
    v.resize(1800, char('a' + (r + c) % 26));
    return v;
  };
  // A text's bytes, one in place.
  auto text = [](sm2::datum_t d) {
    std::string_view v;
    REQUIRE(sm2::datum_bytes(&sm2::type_text, -1, d, v) == 0);
    return std::string(sm2::varlena_payload(v));
  };
  uint64_t oid = 0;
  db.begin();
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "wide", cols, oid,
                            {.column_store = true}) == 0);
  db.commit();
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  std::vector<uint64_t> ids(32);
  for (int r = 0; r < 32; r++) {
    std::vector<std::string> v;
    std::vector<sm2::datum_t> d;
    for (int c = 0; c < n; c++) {
      v.push_back(sm2::make_varlena(value(r, c)));
    }
    for (const std::string &x : v) {
      d.push_back(sm2::datum_from_ptr(x.data()));
    }
    bool null[n] = {};
    REQUIRE_MESSAGE(sm3::tbl_load_add(l, d, null, ids[r]) == 0, sm1::errmsg());
  }
  REQUIRE_MESSAGE(sm3::tbl_load_close(l) == 0, std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(row_groups(db, oid) == 2);
  // Whether ref pins row r, every column of it.
  auto holds = [&](sm3::pin_ref_t ref, int r) {
    std::vector<sm2::datum_t> d(n);
    bool null[n];
    if (sm3::pin_deform(ref, 0, n, d, null) != 0) {
      return false;
    }
    for (int c = 0; c < n; c++) {
      if (null[c] || text(d[c]) != value(r, c)) {
        return false;
      }
    }
    return true;
  };
  // 2. Two reads.
  db.begin(sm1::xctlevel_t::read_committed);
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::pin_ref_t a{}, b{};
  std::string_view tuple;
  REQUIRE_MESSAGE(sm3::tbl_read(t, ids[0], a, tuple) == 0, sm1::errmsg());
  REQUIRE_MESSAGE(sm3::tbl_read(t, ids[20], b, tuple) == 0, sm1::errmsg());
  CHECK(tuple.empty());
  CHECK(holds(a, 0));
  CHECK(holds(b, 20));
  std::vector<sm2::datum_t> d(n);
  bool null[n];
  const uint32_t some[] = {3, 39};
  REQUIRE(sm3::pin_deform_cols(a, some, d, null) == 0);
  CHECK(text(d[39]) == value(0, 39));
  REQUIRE(sm3::pin_decode(b, 7, d[0], null[0]) == 0);
  CHECK(text(d[0]) == value(20, 7));
  CHECK(sm3::pin_tuple(a, tuple) == -1);
  CHECK(holds(a, 0));
  // 3. The copies.
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  std::vector<sm3::pin_ref_t> copies(32);
  sm3::pin_ref_t ref{};
  uint64_t id = 0;
  int rc;
  while ((rc = sm3::tbl_scannxt(scan, id, ref)) == 0) {
    REQUIRE(id - ids[0] < 32);
    REQUIRE_MESSAGE(sm3::pin_copy(ref, copies[id - ids[0]]) == 0,
                    sm1::errmsg());
  }
  CHECK(rc == 1);
  sm3::tbl_scanend(scan);
  CHECK(holds(copies[1], 1));
  CHECK(holds(copies[19], 19));
  // The delta store's: its long values are in TOAST.
  REQUIRE(sm3::pin_decode(copies[31], 0, d[0], null[0]) == 0);
  CHECK_FALSE(null[0]);
  for (sm3::pin_ref_t &c : copies) {
    sm3::unpin(c);
  }
  CHECK(sm3::pin_copy(ref, b) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(b.pin == nullptr);
  // 4. The lock, and the newest version.
  REQUIRE(sm3::tbl_lock(t, ids[2], sm1::SM_LOCKMODE_EX) == 0);
  REQUIRE_MESSAGE(sm3::tbl_read_latest(t, ids[2], a, tuple) == 0,
                  std::string(sm1::errmsg()));
  CHECK(holds(a, 2));
  // 5. A delete, and again.
  REQUIRE_MESSAGE(sm3::tbl_delete(t, ids[3], a, tuple) == 0, sm1::errmsg());
  CHECK(holds(a, 3));
  CHECK(sm3::tbl_delete(t, ids[3], a, tuple) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  CHECK(holds(a, 3));
  // 6. An update whose values point into the pin it replaces.
  REQUIRE(sm3::tbl_read(t, ids[4], a, tuple) == 0);
  REQUIRE(sm3::pin_deform(a, 0, n, d, null) == 0);
  const std::string x = sm2::make_varlena("x");
  d[5] = sm2::datum_from_ptr(x.data());
  REQUIRE_MESSAGE(sm3::tbl_update(t, ids[4], d, {null, n}, a, tuple) == 0,
                  sm1::errmsg());
  CHECK(holds(a, 4));
  REQUIRE(sm3::tbl_scan(t, ids[6], ids[6], scan) == 0);
  REQUIRE(sm3::tbl_scannxt(scan, id, ref) == 0);
  const sm3::place_t place = sm3::tbl_scan_place(scan);
  CHECK(place.rg_id != 0);
  CHECK_MESSAGE(sm3::tbl_delete_at(t, place, id) == 0, sm1::errmsg());
  sm3::tbl_scanend(scan);
  // 7. With no pin.
  CHECK(sm3::tbl_read(t, ids[7], tuple) == -1);
  CHECK(tuple.empty());
  sm3::unpin(a);
  sm3::tbl_close(t);
  db.commit();
  // 8. What is left.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IS, t) == 0);
  size_t left = 0;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  while ((rc = sm3::tbl_scannxt(scan, id, ref)) == 0) {
    left++;
    CHECK((id != ids[3] && id != ids[6]));
  }
  CHECK(rc == 1);
  sm3::tbl_scanend(scan);
  CHECK(left == 30);
  REQUIRE(sm3::tbl_read(t, ids[4], a, tuple) == 0);
  REQUIRE(sm3::pin_decode(a, 5, d[5], null[5]) == 0);
  CHECK(text(d[5]) == "x");
  sm3::unpin(a);
  sm3::tbl_close(t);
  db.commit();
  // 9. A row in a newer row group.
  const auto [old, id7] = [&] {
    db.begin();
    REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IS, t) == 0);
    REQUIRE(sm3::tbl_scan(t, ids[7], ids[7], scan) == 0);
    REQUIRE(sm3::tbl_scannxt(scan, id, ref) == 0);
    std::pair<sm3::place_t, uint64_t> at(sm3::tbl_scan_place(scan), id);
    sm3::tbl_scanend(scan);
    sm3::tbl_close(t);
    db.commit();
    return at;
  }();
  REQUIRE(old.rg_id != 0);
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int r = 7; r < 20; r++) {
    REQUIRE(sm3::tbl_read(t, ids[r], a, tuple) == 0);
    REQUIRE(sm3::pin_deform(a, 0, n, d, null) == 0);
    REQUIRE_MESSAGE(sm3::tbl_update(t, ids[r], d, {null, n}) == 0,
                    sm1::errmsg());
  }
  sm3::unpin(a);
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(seal(db.ss, oid));
  db.begin(sm1::xctlevel_t::read_committed);
  REQUIRE(sm3::tbl_open(db.ss, oid, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_read(t, id7, a, tuple) == 0, sm1::errmsg());
  CHECK(tuple.empty());
  CHECK(holds(a, 7));
  sm3::unpin(a);
  CHECK(sm3::tbl_delete_at(t, old, id7) == -1);
  CHECK_MESSAGE(sm1::errnum() == sm1::SM_ERR_UPDATED, sm1::errmsg());
  sm3::tbl_close(t);
  sm3::abort(db.ss);
}

// Verify a table with no row group gets no column statistics, and its row
// count (../COLSTATS_PLAN.md §3.5).
// 1. Insert 50 rows into the delta store, with row groups of 100 rows.
// 2. ANALYZE: 50 rows live, of some bytes each, and no column's statistics.
// 3. Load a row group, and ANALYZE: 150 rows live, and both columns'.
TEST_CASE("ANALYZE of a column store table with no row group counts rows") {
  col_db_t db(100);
  uint64_t c = make_ab(db, "small", sm2::type_int4.code);
  auto none = [](int, sm2::datum_t *, bool *) {};
  auto stats = [&] {
    analyzed_distinct(db, c, 0, none);
    db.begin();
    std::shared_ptr<const sm3::stats_t> st;
    REQUIRE(sm3::cat_get_stats(db.ss, c, st) == 0);
    REQUIRE(st != nullptr);
    db.commit();
    return st;
  };
  auto row = [](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_int32(i % 10);
  };
  // 1. A load's rows past its last row group go to the delta store.
  load_by(db, c, 50, row);
  REQUIRE(row_groups(db, c) == 0);
  // 2.
  std::shared_ptr<const sm3::stats_t> st = stats();
  CHECK(st->live_rows == 50.0);
  CHECK(st->avg_row_bytes > 0);
  CHECK(st->stats.empty());
  // 3.
  load_by(db, c, 100, row);
  REQUIRE(row_groups(db, c) == 1);
  st = stats();
  CHECK(st->live_rows == 150.0);
  CHECK(st->stats.size() == 2);
}

namespace {

/* The stats key of row group rv of c, as ss's transaction sees it: false
 * if there is none. */
bool stats_in(sm3::session_t *ss, uint64_t c, rgv_t rv, sm3::rg_stats_t &out) {
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  const int rc = sm3::col_stats(t, rv.rg_id, rv.ver, out);
  sm3::tbl_close(t);
  if (rc != 0) {
    REQUIRE(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  }
  return rc == 0;
}

/* The row groups of c, as the open transaction of ss sees them. */
std::vector<rgv_t> rgs_in(sm3::session_t *ss, uint64_t c) {
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  std::vector<sm1::fileset_t> sets;
  REQUIRE(sm1::fileset_list(ss->sm1, sm3::tbl_def(t).storeid, sets) == 0);
  sm3::tbl_close(t);
  std::vector<rgv_t> out;
  for (const sm1::fileset_t &f : sets) {
    out.push_back({f.rg_id, f.ver});
  }
  return out;
}

} // namespace

// Verify a row group's stats key comes and goes with its RG key
// (../COLSTATS_PLAN.md §3.1, §4), with row groups of 100 rows.
// 1. Insert 100 rows and seal them: the key has a sketch of each column
//    and 30 rows, each the row at its rno.
// 2. Delete 10 rows and compact the row group: version 1 has a key, of its
//    27 rows' share, and version 0 none; a snapshot from before the
//    compaction reads version 0's.
// 3. Eliminate the row group: it has none.
// 4. Load a row group past a savepoint and roll back to it: none is left.
//    Load one and abort: none is left.
TEST_CASE("a row group's stats key comes and goes with its RG key") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The seal.
  insert_rows(db, c, 0, 100);
  REQUIRE(seal(db.ss, c));
  const rgv_t v0 = rg_ids(db, c)[0];
  sm3::rg_stats_t st;
  db.begin();
  REQUIRE(stats_in(db.ss, c, v0, st));
  REQUIRE(st.sketches.size() == 2);
  CHECK(st.sketches[0].first == 0);
  CHECK(st.sketches[1].first == 1);
  CHECK(st.rows.size() == 30);
  for (const auto &[rno, row] : st.rows) {
    CHECK(stored_int4(row, 0) == int32_t(rno));
  }
  db.commit();
  // 2. The compaction, and a snapshot from before it.
  delete_rows(db, c, 0, 10);
  sm3::session_t *old = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), old) == 0);
  REQUIRE(sm3::begin(old, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(rgs_in(old, c).size() == 1);
  REQUIRE(compact(db.ss, c, v0));
  const rgv_t v1{v0.rg_id, v0.ver + 1};
  db.begin();
  REQUIRE(stats_in(db.ss, c, v1, st));
  CHECK(st.rows.size() == 27);
  CHECK(!stats_in(db.ss, c, v0, st));
  db.commit();
  CHECK(stats_in(old, c, v0, st));
  CHECK(st.rows.size() == 30);
  REQUIRE(sm3::commit(old) == 0);
  sm3::session_close(old);
  // 3. The elimination.
  REQUIRE(eliminate(db.ss, c, v1));
  db.begin();
  CHECK(!stats_in(db.ss, c, v1, st));
  db.commit();
  // 4. The rollbacks.
  auto load = [&] {
    sm3::table_t *w = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, w) == 0);
    sm3::loader_t *l = nullptr;
    REQUIRE(sm3::tbl_load_open(w, l) == 0);
    for (int i = 0; i < 100; i++) {
      row_t row(1000 + i, "x");
      uint64_t id = 0;
      REQUIRE(sm3::tbl_load_add(l, row.d, row.null, id) == 0);
    }
    REQUIRE(sm3::tbl_load_close(l) == 0);
    sm3::tbl_close(w);
    const std::vector<rgv_t> rgs = rgs_in(db.ss, c);
    REQUIRE(rgs.size() == 1);
    REQUIRE(stats_in(db.ss, c, rgs[0], st));
    return rgs[0];
  };
  db.begin();
  const int mark = sm3::savepoint(db.ss);
  REQUIRE(mark > 0);
  const rgv_t undone = load();
  REQUIRE(sm3::rollback(db.ss, mark) == 0);
  CHECK(!stats_in(db.ss, c, undone, st));
  db.commit();
  db.begin();
  const rgv_t aborted = load();
  REQUIRE(sm3::abort(db.ss) == 0);
  db.begin();
  CHECK(!stats_in(db.ss, c, aborted, st));
  db.commit();
}

// Verify the rows a row group stores for ANALYZE are drawn uniformly, and
// a damaged stats key is refused.
// 1. Load 200 row groups of 100 rows. Each stores 30 rows, no two the same.
// 2. Each rno is drawn about 60 times: within 5 standard deviations.
// 3. Encode a stats key's value and decode it: as it was. Cut short at any
//    byte, or a byte too long, it is refused.
TEST_CASE("a row group's stored rows are drawn uniformly") {
  col_db_t db(100);
  uint64_t c = make_ab(db, "drawn", sm2::type_int4.code);
  // 1.
  load_by(db, c, 20000, [](int i, sm2::datum_t *d, bool *) {
    d[0] = d[1] = sm2::datum_from_int32(i);
  });
  std::vector<int> times(100, 0);
  sm3::rg_stats_t st;
  db.begin();
  const std::vector<rgv_t> rgs = rgs_in(db.ss, c);
  REQUIRE(rgs.size() == 200);
  for (const rgv_t &rg : rgs) {
    REQUIRE(stats_in(db.ss, c, rg, st));
    std::set<uint32_t> rnos;
    for (const auto &row : st.rows) {
      REQUIRE(row.first < 100);
      rnos.insert(row.first);
      times[row.first]++;
    }
    REQUIRE(rnos.size() == 30);
  }
  db.commit();
  // 2.
  CHECK(*std::min_element(times.begin(), times.end()) > 60 - 33);
  CHECK(*std::max_element(times.begin(), times.end()) < 60 + 33);
  // 3.
  std::string bytes;
  sm3::rg_stats_encode(st, bytes);
  sm3::rg_stats_t back;
  REQUIRE(sm3::rg_stats_decode(bytes, back) == 0);
  CHECK(back.sketches == st.sketches);
  CHECK(back.rows == st.rows);
  size_t refused = 0;
  for (size_t n = 0; n < bytes.size(); n++) {
    refused += sm3::rg_stats_decode({bytes.data(), n}, back) == -1;
  }
  CHECK(refused == bytes.size());
  CHECK(sm3::rg_stats_decode(bytes + "x", back) == -1);
}

// Verify ANALYZE refuses a stored row whose values its columns' types do
// not frame, with SM_ERR_CORRUPT, and reads past none (ISSUE.md 1.21).
// 1. Load 2 row groups of 100 rows of a int4 and b text.
// 2. In a transaction, replace the first stored row of the first row
//    group's stats key with one of: a of 3 bytes; b empty; b whose
//    varlena header says 5 bytes, of 2; a value past b. ANALYZE fails with
//    SM_ERR_CORRUPT. Abort, which puts the key back.
// 3. ANALYZE of the keys as written succeeds.
TEST_CASE("ANALYZE refuses a stored row its types do not frame") {
  col_db_t db(100);
  uint64_t c = make_ab(db, "framed", sm2::type_text.code);
  // 1.
  const std::string v = sm2::make_varlena("v");
  load_by(db, c, 200, [&](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_ptr(v.data());
  });
  db.begin();
  const rgv_t rv = rgs_in(db.ss, c).at(0);
  sm3::rg_stats_t good;
  REQUIRE(stats_in(db.ss, c, rv, good));
  db.commit();
  REQUIRE(!good.rows.empty());
  // A value of the row: its 2-byte length, then its bytes.
  auto value = [](std::string_view b) {
    std::string v{char(b.size() >> 8), char(b.size() & 0xff)};
    return v.append(b);
  };
  const std::string a = good.rows[0].second.substr(0, 6);
  const std::string b = value(v);
  REQUIRE(a.substr(0, 2) == std::string("\x00\x04", 2));
  REQUIRE(good.rows[0].second == a + b);
  // ANALYZE of c in the open transaction; 0 or -1.
  auto analyze = [&]() {
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    std::mt19937_64 rng(7);
    const int rc = sm3::analyze_table(t, 1, rng);
    sm3::tbl_close(t);
    return rc;
  };
  // 2.
  const std::vector<std::string> bad = {value("abc") + b, a + value(""),
                                        a + value(std::string("\x0bv", 2)),
                                        a + b + "\xff\xff"};
  for (const std::string &row : bad) {
    CAPTURE(row.size());
    sm3::rg_stats_t st = good;
    st.rows[0].second = row;
    std::string bytes;
    sm3::rg_stats_encode(st, bytes);
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    const uint64_t store = sm3::tbl_def(t).storeid;
    sm3::tbl_close(t);
    REQUIRE(sm1::update(db.s, store, sm3::rg_stats_key(rv.rg_id, rv.ver),
                        bytes) == 0);
    CHECK(analyze() == -1);
    CHECK_MESSAGE(sm1::errnum() == sm1::SM_ERR_CORRUPT,
                  std::string(sm1::errmsg()));
    REQUIRE(sm3::abort(db.ss) == 0);
  }
  // 3.
  db.begin();
  CHECK_MESSAGE(analyze() == 0, std::string(sm1::errmsg()));
  db.commit();
}

// Verify the histogram of a clustered column has no gap: every row group
// has rows in the sample (dg issue 96).
// 1. Load a = i into 300 row groups of 100 rows.
// 2. ANALYZE at target 100: a sample of the 9,000 rows stored.
// 3. Each of the 100 parts of a's histogram holds about 300 rows: 200 to
//    400.
TEST_CASE("ANALYZE's histogram of a clustered column has no gap") {
  col_db_t db(100);
  uint64_t c = make_ab(db, "gaps", sm2::type_int4.code);
  auto row = [](int i, sm2::datum_t *d, bool *) {
    d[0] = d[1] = sm2::datum_from_int32(i);
  };
  // 1. and 2.
  load_by(db, c, 30000, row);
  analyzed_distinct(db, c, 0, row, 1, 100);
  // 3.
  db.begin();
  std::shared_ptr<const sm3::stats_t> st;
  REQUIRE(sm3::cat_get_stats(db.ss, c, st) == 0);
  REQUIRE(st != nullptr);
  REQUIRE(st->stats.size() == 2);
  const std::vector<std::string> &bounds = st->stats[0].bounds;
  REQUIRE(bounds.size() == 101);
  auto value = [&](size_t i) {
    int32_t v;
    memcpy(&v, bounds[i].data(), 4);
    return v;
  };
  for (size_t i = 1; i < bounds.size(); i++) {
    CHECK(value(i) - value(i - 1) > 200);
    CHECK(value(i) - value(i - 1) < 400);
  }
  db.commit();
}

// Verify a column of few values keeps its count and its whole list of
// common values, which a sketch's error would cost it.
// 1. Load b = i % 7 into 300 row groups of 100 rows.
// 2. ANALYZE at target 10.
// 3. b has 7 distinct values, each a common value.
TEST_CASE("ANALYZE's sketch keeps a column of few values exact") {
  col_db_t db(100);
  uint64_t c = make_ab(db, "seven", sm2::type_int4.code);
  // 1. and 2.
  auto seven = [](int i, sm2::datum_t *d, bool *) {
    d[0] = sm2::datum_from_int32(i);
    d[1] = sm2::datum_from_int32(i % 7);
  };
  load_by(db, c, 30000, seven);
  CHECK(analyzed_distinct(db, c, 0, seven) == 7.0);
  // 3.
  db.begin();
  std::shared_ptr<const sm3::stats_t> st;
  REQUIRE(sm3::cat_get_stats(db.ss, c, st) == 0);
  REQUIRE(st != nullptr);
  for (const sm3::stat_t &stat : st->stats) {
    if (1 == stat.position) {
      CHECK(stat.mcv.size() == 7);
    }
  }
  db.commit();
}

// Verify a delete of a delta row takes the row from the count toward the
// seal (dg issue 52).
// 1. Attach a sealer, with row groups of 100 rows. Commit one row, then
//    delete it and commit.
// 2. Commit 99 rows: 99 are live, and the count says 99, not 100.
// 3. Commit one more row: 100 are live, and the table is sealed.
TEST_CASE("a delete in the delta store lowers the count toward a seal") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  // 1. A row, and its delete.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r(1000, "gone");
  uint64_t id = 0;
  REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  sm3::tbl_close(t);
  db.commit();
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete(t, id) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  // 2. 99 rows: no seal.
  insert_rows(db, c, 0, 99);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  // 3. One more: 100 live rows.
  insert_rows(db, c, 99, 100);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
}

// Verify a table that hovers under a full row group is looked at once for
// each fifth of one, not at each commit (dg issue 52).
// 1. Attach a sealer, with row groups of 100 rows. Commit 99 rows.
// 2. Commit a delete of a row and an insert of one: the count says 100, and
//    the job finds 99 rows.
// 3. Do so again: two jobs in a row find too few rows, and the count falls
//    by a fifth of a row group.
// 4. Commit one row: 100 are live, and the seal waits for its fifth.
// 5. Commit 20 more rows: the table is sealed.
TEST_CASE("a table under a full row group is not looked at for each commit") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  // The _ids of the table, in order.
  auto ids_of = [&] {
    std::vector<uint64_t> all;
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    sm3::scan_t *scan = nullptr;
    REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
    uint64_t id;
    std::string_view tuple;
    while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
      all.push_back(id);
    }
    sm3::tbl_scanend(scan);
    sm3::tbl_close(t);
    db.commit();
    std::sort(all.begin(), all.end());
    return all;
  };
  // Delete the row _id, and insert row v, in a transaction.
  auto swap = [&](uint64_t id, int v) {
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    REQUIRE_MESSAGE(sm3::tbl_delete(t, id) == 0, sm1::errmsg());
    row_t r(v, "u");
    uint64_t nid = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, nid) == 0);
    sm3::tbl_close(t);
    db.commit();
  };
  // 1. 99 rows.
  insert_rows(db, c, 0, 99);
  sm3::sealer_wait_idle(db.cat);
  // 2. and 3. Two swaps.
  swap(ids_of()[0], 5000);
  sm3::sealer_wait_idle(db.cat);
  swap(ids_of()[0], 5001);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  // 4. One row: 100 live, and no seal yet.
  insert_rows(db, c, 99, 100);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  // 5. 20 more rows.
  insert_rows(db, c, 100, 120);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
}

/* The _ids of table c, in order. */
std::vector<uint64_t> table_ids(col_db_t &db, uint64_t c) {
  std::vector<uint64_t> all;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    all.push_back(id);
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  std::sort(all.begin(), all.end());
  return all;
}

/* Delete the rows ids of table c, in a transaction of their own. */
void delete_ids(col_db_t &db, uint64_t c, const std::vector<uint64_t> &ids) {
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (uint64_t id : ids) {
    REQUIRE_MESSAGE(sm3::tbl_delete(t, id) == 0, sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
}

// Verify rows committed while a seal job waits are counted once (dg issue
// 91).
// 1. Attach a sealer, with row groups of 100 rows, whose worker waits at a
//    gate before its first job.
// 2. Commit 100 rows, which queues the seal. Delete four. Commit two more.
// 3. Open the gate, and wait for the sealer: it runs one job, which finds 98
//    live rows.
// 4. Commit two rows: 100 are live, and the table is sealed.
TEST_CASE("rows committed while a seal job waits are counted once") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  // 1. The gate.
  std::promise<void> open_gate;
  std::shared_future<void> gate = open_gate.get_future().share();
  REQUIRE(sm3::sealer_attach(db.cat, [env, gate]() -> sm1::session_t * {
            gate.wait();
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  // 2. The rows.
  insert_rows(db, c, 0, 100);
  delete_ids(db, c,
             {table_ids(db, c)[0], table_ids(db, c)[1], table_ids(db, c)[2],
              table_ids(db, c)[3]});
  insert_rows(db, c, 100, 102);
  // 3. The job.
  open_gate.set_value();
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  // 4. Two rows.
  insert_rows(db, c, 102, 104);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
}

// Verify rows a seal job's scan sees, whose count arrives after the scan,
// are counted once (dg issue 91).
// 1. Attach a sealer, with row groups of 100 rows, whose worker waits at a
//    gate before its first job.
// 2. Commit 100 rows, which queues the seal. Delete four.
// 3. Commit two more rows, and when the commit is visible, and sm3 has not
//    counted it, open the gate and wait for the sealer: the job sees 98
//    live rows, and finds too few.
// 4. Commit two rows: 100 are live, and the table is sealed.
TEST_CASE("rows a seal job saw are not counted again when their commit "
          "reports") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  // 1. The gate.
  std::promise<void> open_gate;
  std::shared_future<void> gate = open_gate.get_future().share();
  REQUIRE(sm3::sealer_attach(db.cat, [env, gate]() -> sm1::session_t * {
            gate.wait();
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  // 2. The rows.
  insert_rows(db, c, 0, 100);
  delete_ids(db, c,
             {table_ids(db, c)[0], table_ids(db, c)[1], table_ids(db, c)[2],
              table_ids(db, c)[3]});
  // 3. The job, between the commit and its count.
  insert_rows(db, c, 100, 102, [&] {
    open_gate.set_value();
    sm3::sealer_wait_idle(db.cat);
  });
  CHECK(row_groups(db, c) == 0);
  // 4. Two rows.
  insert_rows(db, c, 102, 104);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
}

// Verify rows committed under a table lock that keeps a seal job off are
// counted once (dg issue 91).
// 1. Attach a sealer, with row groups of 100 rows, whose worker waits at a
//    gate before its first job, and whose job waits at a second gate before
//    its first attempt.
// 2. Commit 100 rows, which queues the seal. Delete four.
// 3. Open the first gate, and wait until the job is at the second.
// 4. Take the exclusive table lock, and insert two rows in that
//    transaction.
// 5. Open the second gate, and wait until the job tries a second time: the
//    first try found the table locked. Commit: the job's scan sees 98 live
//    rows, and finds too few.
// 6. Commit two rows: 100 are live, and the table is sealed.
TEST_CASE("rows committed under a table lock that keeps a seal off are "
          "counted once") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  // 1. The gates.
  std::promise<void> open_gate, open_job, at_job;
  std::shared_future<void> gate = open_gate.get_future().share();
  std::shared_future<void> job = open_job.get_future().share();
  std::atomic<int> tries = 0;
  REQUIRE(sm3::sealer_attach(db.cat, [env, gate]() -> sm1::session_t * {
            gate.wait();
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  sm3::sealer_test_before_seal(db.cat, [&] {
    if (tries++ == 0) {
      at_job.set_value();
      job.wait();
    }
    return 0;
  });
  // 2. The rows.
  insert_rows(db, c, 0, 100);
  std::vector<uint64_t> ids = table_ids(db, c);
  delete_ids(db, c, {ids[0], ids[1], ids[2], ids[3]});
  // 3. The job, at its gate.
  open_gate.set_value();
  at_job.get_future().wait();
  // 4. The lock, and two rows.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_EX, t) == 0);
  for (int i = 100; i < 102; i++) {
    row_t r(i, "n" + std::to_string(i % 7));
    uint64_t id;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  // 5. The job's tries, then the commit.
  open_job.set_value();
  for (int i = 0; i < 10000 && tries < 2; i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(tries >= 2);
  db.commit();
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  // 6. Two rows.
  insert_rows(db, c, 102, 104);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
}

// Verify a commit's count that arrives after both attempts of a seal job
// failed is not discarded (dg issue 97).
// 1. Attach a sealer, with row groups of 100 rows, whose worker waits at a
//    gate before its first job. The first attempt fails with a retryable
//    error, and the retry with an error that is not.
// 2. Commit 100 rows, which queues the seal. Delete them.
// 3. Commit 99 rows, and when the commit is visible, and sm3 has not
//    counted it, open the gate and wait for the sealer: the job fails.
// 4. Commit one row: 100 are counted, and the table is sealed.
TEST_CASE("a failed seal retry does not discard a later commit's count") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  // 1. The gate, and the errors.
  std::promise<void> open_gate;
  std::shared_future<void> gate = open_gate.get_future().share();
  REQUIRE(sm3::sealer_attach(db.cat, [env, gate]() -> sm1::session_t * {
            gate.wait();
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  std::atomic<int> attempts = 0;
  sm3::sealer_test_before_seal(db.cat, [&] {
    switch (attempts++) {
    case 0:
      return sm1::seterr(sm1::SM_ERR_CONFLICT, "injected");
    case 1:
      return sm1::seterr(sm1::SM_ERR_IO, "injected");
    default:
      return 0;
    }
  });
  // 2. The rows.
  insert_rows(db, c, 0, 100);
  std::vector<uint64_t> ids = table_ids(db, c);
  delete_ids(db, c, ids);
  // 3. The job, between the commit and its count.
  insert_rows(db, c, 100, 199, [&] {
    open_gate.set_value();
    sm3::sealer_wait_idle(db.cat);
  });
  CHECK(attempts == 2);
  CHECK(row_groups(db, c) == 0);
  // 4. One row.
  insert_rows(db, c, 199, 200);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
}

// Verify the seal counts of deep savepoints are added to the depth above
// once each, not again at every level (dg issue 55).
// 1. Put an entry for each depth 0 to 256 in a session's count stack, each
//    for a table of its own with one row, and a delete mark of its own.
// 2. Merge to depth 1: 512 map entries are updated, one for each insert and
//    mark of the 256 deeper entries, not the 65,792 that adding each entry
//    to the next, level by level, takes; one entry is left, at depth 0,
//    with every table and mark, each counted once.
// 3. With entries at depths 0, 3 and 4: merging to depth 3 leaves two, the
//    second the sum of the deeper two, at depth 2.
TEST_CASE("the seal counts of deep savepoints merge once each") {
  col_db_t db(100);
  sm3::session_t *s = db.ss;
  // 1. The stack.
  for (int depth = 0; depth <= 256; depth++) {
    sm3::col_counts_t c;
    c.depth = depth;
    c.inserts[1000 + depth] = {1, 10, 20};
    c.marks[{2000 + static_cast<uint64_t>(depth), 1, 0}] = {1, 5, 100};
    s->col_counts.push_back(std::move(c));
  }
  // 2. One merge.
  CHECK(sm3::merge_counts(s, 1) == 2 * 256);
  REQUIRE(s->col_counts.size() == 1);
  CHECK(s->col_counts[0].depth == 0);
  CHECK(s->col_counts[0].inserts.size() == 257);
  CHECK(s->col_counts[0].marks.size() == 257);
  uint64_t rows = 0, bytes = 0, total = 0, marks = 0;
  for (const auto &[oid, n] : s->col_counts[0].inserts) {
    rows += n.rows;
    bytes += n.bytes;
    total += n.total;
  }
  for (const auto &[key, m] : s->col_counts[0].marks) {
    marks += m.n;
    CHECK(m.before == 5);
    CHECK(m.rows == 100);
  }
  CHECK(rows == 257);
  CHECK(bytes == 2570);
  CHECK(total == 5140);
  CHECK(marks == 257);
  s->col_counts.clear();
  // 3. A gap.
  for (int depth : {0, 3, 4}) {
    sm3::col_counts_t c;
    c.depth = depth;
    c.inserts[7] = {1, 10, 20};
    s->col_counts.push_back(std::move(c));
  }
  CHECK(sm3::merge_counts(s, 3) == 1);
  REQUIRE(s->col_counts.size() == 2);
  CHECK(s->col_counts[0].depth == 0);
  CHECK(s->col_counts[0].inserts[7].rows == 1);
  CHECK(s->col_counts[1].depth == 2);
  CHECK(s->col_counts[1].inserts[7].rows == 2);
  CHECK(s->col_counts[1].inserts[7].bytes == 20);
  s->col_counts.clear();
}

namespace {

/* The TOAST chunks of table oid that ss's open transaction sees. */
size_t toast_chunks(sm3::session_t *ss, sm1::session_t *s, uint64_t oid) {
  std::shared_ptr<const sm3::table_def_t> def = sm3::cat_get_table(ss, oid);
  std::string lo = "\xff\xff", hi = lo + std::string(32, '\xff');
  sm1::scan_t *c = nullptr;
  REQUIRE(sm1::scan(s, def->storeid, lo.data(), lo.size(), 1, hi.data(),
                    hi.size(), 1, c) == 0);
  size_t n = 0;
  std::string_view k, d;
  int rc;
  while ((rc = sm1::scannxt(c, k, d)) == 0) {
    n++;
  }
  sm1::scanend(c);
  REQUIRE(rc == 1);
  return n;
}

/* Every row of table oid, a to b whole, in ss's open transaction. */
std::map<int32_t, std::string> whole_rows(sm3::session_t *ss, uint64_t oid) {
  std::map<int32_t, std::string> out;
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, oid, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  int rc;
  while ((rc = sm3::tbl_scannxt(scan, id, tuple)) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
    std::string_view bytes;
    REQUIRE(sm2::datum_bytes(&sm2::type_text, -1, d[1], bytes) == 0);
    // A value out of line is fetched, with no varlena header.
    std::string full(sm2::varlena_payload(bytes));
    if (sm2::varlena_is_toast(bytes)) {
      REQUIRE_MESSAGE(sm3::tbl_fetch(t, bytes, full) == 0, sm1::errmsg());
    }
    out[sm2::datum_to_int32(d[0])] = full;
  }
  REQUIRE_MESSAGE(rc == 1, sm1::errmsg());
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  return out;
}

} // namespace

// Verify the seal erases the TOAST chunks of the rows it takes, and a
// snapshot older than its commit still reads them (../COLSTORE.md
// §10.1), with row groups of 100 rows and TOAST on.
// 1. Insert 100 rows whose b is 2,000 bytes: in the delta store, b
//    out of line, in TOAST chunks, as the tuple is past 2,000 bytes.
// 2. S2 takes an RR snapshot, and reads every row.
// 3. Seal: a row group of 100 rows; no TOAST chunk is left.
// 4. A scan gives every b whole, from the row group's CG; S2 still
//    reads every b whole, from the chunks.
TEST_CASE("the seal erases its rows' TOAST chunks") {
  col_db_t db(100, true);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  auto b_of = [](int i) { return std::string(2000, 'a' + i % 26); };
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int i = 0; i < 100; i++) {
    row_t r(i, b_of(i));
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_insert(t, r.d, r.null, id) == 0, sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
  db.begin();
  CHECK(toast_chunks(db.ss, db.s, c) >= 100);
  db.commit();
  // 2. An older snapshot.
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::tbl_close(t);
  REQUIRE(toast_chunks(ss2, s2, c) >= 100);
  // 3. The seal.
  sm1::session_t *s3 = db.open();
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s3, ss3) == 0);
  REQUIRE(seal(ss3, c));
  CHECK(row_groups(db, c) == 1);
  db.begin();
  CHECK(toast_chunks(db.ss, db.s, c) == 0);
  db.commit();
  // 4. Every b whole, now and at the older snapshot.
  db.begin(sm1::xctlevel_t::repeatable_read);
  auto now = whole_rows(db.ss, c);
  db.commit();
  REQUIRE(now.size() == 100);
  auto old = whole_rows(ss2, c);
  REQUIRE(old.size() == 100);
  for (int i = 0; i < 100; i++) {
    CHECK(now[i] == b_of(i));
    CHECK(old[i] == b_of(i));
  }
  REQUIRE(sm3::commit(ss2) == 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a scan's bounds on a text column skip only the row groups
// that cannot match: a CG's keys are of its values' payloads, past
// their varlena headers, as the bounds' are (../COLSTORE.md §6), with
// row groups of 100 rows.
// 1. Load 300 rows: b is "aa" in the first row group, "mm" in the
//    second, "zz" in the third.
// 2. b < 'b', 'm' <= b < 'n', and b = 'zz' each give one row group's
//    100 rows; b > 'zzz' gives none.
TEST_CASE("a scan's bounds on a text column skip only what cannot match") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 300; i++) {
    row_t r(i, i < 100 ? "aa" : i < 200 ? "mm" : "zz");
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, r.d, r.null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(row_groups(db, c) == 3);
  db.begin();
  const sm2::collation_t *coll =
      sm3::cat_get_table(db.ss, c)->columns[1].collation;
  db.commit();
  auto key = [&](std::string_view v) {
    std::string k;
    REQUIRE(sm2::type_text.key_encode(v, -1, coll, k) == 0);
    return k;
  };
  // 2. The bounds.
  sm3::col_bound_t lt{1, {}};
  lt.bound.not_null = lt.bound.has_hi = true;
  lt.bound.hi_incl = false;
  lt.bound.hi = key("b");
  CHECK(scan_rows(db, c, {}, {lt}).size() == 100);
  sm3::col_bound_t range{1, {}};
  range.bound.not_null = range.bound.has_lo = range.bound.has_hi = true;
  range.bound.lo = key("m");
  range.bound.hi_incl = false;
  range.bound.hi = key("n");
  CHECK(scan_rows(db, c, {}, {range}).size() == 100);
  sm3::col_bound_t eq{1, {}};
  eq.bound.not_null = eq.bound.has_in = true;
  eq.bound.in = {key("zz")};
  CHECK(scan_rows(db, c, {}, {eq}).size() == 100);
  sm3::col_bound_t past{1, {}};
  past.bound.not_null = past.bound.has_lo = true;
  past.bound.lo_incl = false;
  past.bound.lo = key("zzz");
  CHECK(scan_rows(db, c, {}, {past}).empty());
}

// Verify a second write of a row of a row group in one statement fails
// with SM_ERR_SELFMODIFIED, as a row store table's does, and a later
// statement's sees the first, with row groups of 100 rows.
// 1. Load 100 rows: one row group.
// 2. In one statement, delete a = 5 by its name twice: the second
//    fails with SM_ERR_SELFMODIFIED; so does an update of it after.
// 3. In one statement, update a = 6 by its name twice: the same.
// 4. In the next statement, a delete of a = 5 by its name is
//    SM_ERR_NOTFOUND, and of a = 6 SM_ERR_UPDATED: its new version is
//    in the delta store.
TEST_CASE("a second write of a row group's row in a statement is "
          "self-modified") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, 100);
  auto [rg5, id5] = where(db, c, 5);
  auto [rg6, id6] = where(db, c, 6);
  REQUIRE(rg5.rg_id != 0);
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r5(5, "u"), r6(6, "u");
  // 2. Two deletes.
  REQUIRE(sm3::stmt_begin(db.ss) == 0);
  REQUIRE(sm3::tbl_delete_at(t, rg5, id5) == 0);
  CHECK(sm3::tbl_delete_at(t, rg5, id5) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_SELFMODIFIED);
  CHECK(sm3::tbl_update_at(t, rg5, id5, r5.d, r5.null) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_SELFMODIFIED);
  // 3. Two updates.
  REQUIRE(sm3::tbl_update_at(t, rg6, id6, r6.d, r6.null) == 0);
  CHECK(sm3::tbl_update_at(t, rg6, id6, r6.d, r6.null) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_SELFMODIFIED);
  // 4. The next statement.
  REQUIRE(sm3::stmt_begin(db.ss) == 0);
  CHECK(sm3::tbl_delete_at(t, rg5, id5) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  CHECK(sm3::tbl_delete_at(t, rg6, id6) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_UPDATED);
  sm3::tbl_close(t);
  db.commit();
  CHECK(scan_rows(db, c).size() == 99);
}

// Verify a prepared transaction's delta rows and deleted rows count
// toward the seal and RG compaction at its COMMIT PREPARED, and not
// after ROLLBACK PREPARED, with row groups of 100 rows.
// 1. Attach a sealer. Insert 60 rows and prepare; COMMIT PREPARED;
//    insert 40 more: the 100 are a row group's worth, and are sealed.
// 2. Delete 20 of its rows and prepare; COMMIT PREPARED: a fifth dead,
//    the row group is compacted into one of 80 rows.
// 3. Insert 100 rows and prepare; ROLLBACK PREPARED: nothing is
//    sealed, and 80 rows are left.
TEST_CASE("a prepared transaction's rows count at COMMIT PREPARED") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  // S2 prepares; a session with a prepared transaction begins no
  // other until it is resolved.
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  auto insert_prepared = [&](int from, int to, const char *gid) {
    REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
    for (int i = from; i < to; i++) {
      row_t r(i, "p");
      uint64_t id = 0;
      REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
    }
    sm3::tbl_close(t);
    REQUIRE_MESSAGE(sm3::prepare(ss2, gid) == 0, sm1::errmsg());
  };
  // 1. Inserts.
  insert_prepared(0, 60, "g1");
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "g1") == 0, sm1::errmsg());
  insert_rows(db, c, 60, 100);
  sm3::sealer_wait_idle(db.cat);
  std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 1);
  // 2. Deletes.
  std::vector<std::pair<sm3::place_t, uint64_t>> names;
  for (int a = 0; a < 20; a++) {
    names.push_back(where(db, c, a));
  }
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (auto [rg, id] : names) {
    REQUIRE(sm3::tbl_delete_at(t, rg, id) == 0);
  }
  sm3::tbl_close(t);
  REQUIRE_MESSAGE(sm3::prepare(ss2, "g2") == 0, sm1::errmsg());
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "g2") == 0, sm1::errmsg());
  sm3::sealer_wait_idle(db.cat);
  std::vector<rgv_t> after = rg_ids(db, c);
  REQUIRE(after.size() == 1);
  CHECK(after[0] != rgs[0]);
  CHECK(rg_rows(db, c) == 80);
  // 3. An abort.
  insert_prepared(1000, 1100, "g3");
  REQUIRE_MESSAGE(sm3::abort_prepared(db.ss, "g3") == 0, sm1::errmsg());
  sm3::sealer_wait_idle(db.cat);
  CHECK(rg_ids(db, c) == after);
  CHECK(scan_rows(db, c).size() == 80);
  sm3::sealer_detach(db.cat);
  sm3::session_close(ss2);
}

// Verify a resolver that commits a prepared transaction as soon as its
// gid is listed finds its seal counts (dg issue 61).
// 1. Attach a sealer. A resolver thread lists the prepared transactions
//    in a loop, and commits each at once.
// 2. Insert 100 rows, a row group's worth, and prepare, thirty times. A
//    deep stack of savepoint counts, of tables that are not there, makes
//    the merge of the counts long, to widen the window a late
//    registration had.
// 3. Every transaction is resolved, none has counts left, and the 3,000
//    rows are in row groups: each one's counts were there at its COMMIT
//    PREPARED.
TEST_CASE("a prepared transaction's counts are there when it is listed") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  // 1. The sealer and the resolver.
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  constexpr int rounds = 30;
  std::atomic<int> resolved{0};
  std::atomic<bool> stop{false};
  std::thread resolver([&] {
    sm1::session_t *s3 = db.open();
    sm3::session_t *ss3 = nullptr;
    REQUIRE(sm3::session_open(db.cat, s3, ss3) == 0);
    while (!stop.load()) {
      std::vector<sm1::prepared_t> list;
      if (sm1::list_prepared(s3, list) != 0) {
        continue;
      }
      for (const sm1::prepared_t &p : list) {
        if (sm3::commit_prepared(ss3, p.gid) == 0) {
          resolved++;
        }
      }
    }
    sm3::session_close(ss3);
  });
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  // 2. The prepares.
  for (int k = 0; k < rounds; k++) {
    REQUIRE_MESSAGE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0,
                    sm1::errmsg());
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
    for (int i = 0; i < 100; i++) {
      row_t r(k * 100 + i, "p");
      uint64_t id = 0;
      REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
    }
    sm3::tbl_close(t);
    for (int d = 1; d <= 100000; d++) {
      sm3::col_counts_t n;
      n.depth = d;
      n.inserts[(uint64_t(1) << 40) + d] = {1, 10, 20};
      ss2->col_counts.push_back(std::move(n));
    }
    REQUIRE_MESSAGE(sm3::prepare(ss2, "r" + std::to_string(k)) == 0,
                    sm1::errmsg());
    while (resolved.load() <= k) {
      std::this_thread::yield();
    }
  }
  stop = true;
  resolver.join();
  // 3. The counts.
  sm3::sealer_wait_idle(db.cat);
  CHECK(resolved.load() == rounds);
  CHECK(rg_rows(db, c) == 100 * rounds);
  sm3::sealer_detach(db.cat);
  sm3::session_close(ss2);
}

// Verify a prepare that fails leaves the counts of the gid's other
// transaction, and its own to its abort.
// 1. Attach a sealer. Insert 60 rows in one session and prepare as "dup".
// 2. In another, insert 40 rows and prepare as "dup": it fails, the gid is
//    in use. Abort it.
// 3. COMMIT PREPARED "dup": its 60 counted, and not the 40 of the failed.
//    Insert 40 more: the 100 are a row group's worth, and are sealed.
TEST_CASE("a prepare that fails leaves the counts of a prepared gid") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  auto insert = [&](sm3::session_t *ss, int from, int to) {
    REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    for (int i = from; i < to; i++) {
      row_t r(i, "p");
      uint64_t id = 0;
      REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
    }
    sm3::tbl_close(t);
  };
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  // 1. The first.
  insert(ss2, 0, 60);
  REQUIRE_MESSAGE(sm3::prepare(ss2, "dup") == 0, sm1::errmsg());
  // 2. The second.
  insert(ss3, 60, 100);
  CHECK(sm3::prepare(ss3, "dup") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_EXISTS);
  CHECK(sm3::abort(ss3) == 0);
  // 3. The counts.
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "dup") == 0, sm1::errmsg());
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  insert_rows(db, c, 100, 140);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
  sm3::session_close(ss3);
  sm3::session_close(ss2);
}

// Verify the counts of a prepared transaction go with it, not with its gid
// (dg issue 62).
// 1. Attach a sealer. Insert 60 rows in one session and prepare as "g".
//    The transaction carries a function that, as it commits, inserts 40
//    rows in another session and prepares them as "g": sm1 has freed the
//    gid by then, before sm3 has finished with the commit.
// 2. COMMIT PREPARED "g": the 60 rows count. COMMIT PREPARED "g" again: the
//    40 rows count, and the 100 are a row group's worth, and are sealed.
TEST_CASE("a prepared transaction's counts do not follow a reused gid") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  auto insert = [&](sm3::session_t *ss, int from, int to) {
    REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    for (int i = from; i < to; i++) {
      row_t r(i, "p");
      uint64_t id = 0;
      REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
    }
    sm3::tbl_close(t);
  };
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  // 1. The first, and the function that prepares the second.
  insert(ss2, 0, 60);
  REQUIRE(sm1::on_commit(ss2->sm1, [&] {
            insert(ss3, 60, 100);
            CHECK(sm3::prepare(ss3, "g") == 0);
          }) == 0);
  REQUIRE_MESSAGE(sm3::prepare(ss2, "g") == 0, sm1::errmsg());
  // 2. The two commits.
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "g") == 0, sm1::errmsg());
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "g") == 0, sm1::errmsg());
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
  sm3::session_close(ss3);
  sm3::session_close(ss2);
}

// Verify a prepare that fails leaves the counts as they were, for a rollback
// to a savepoint (dg issue 63).
// 1. Attach a sealer. Set a savepoint, insert 40 rows and prepare with an
//    empty gid: it fails. Roll back to the savepoint, and commit: no row.
// 2. Insert 60 rows, then 40 more, in transactions of their own: the 100
//    are a row group's worth only with both, and are sealed.
TEST_CASE("a failed prepare leaves the counts to a rollback") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  // 1. The failed prepare.
  REQUIRE(sm3::begin(db.ss, sm1::xctlevel_t::read_committed) == 0);
  const int mark = sm3::savepoint(db.ss);
  REQUIRE(mark > 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int i = 0; i < 40; i++) {
    row_t r(i, "p");
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  CHECK(sm3::prepare(db.ss, "") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  REQUIRE_MESSAGE(sm3::rollback(db.ss, mark) == 0, sm1::errmsg());
  REQUIRE_MESSAGE(sm3::commit(db.ss) == 0, sm1::errmsg());
  // 2. The rows that stay.
  insert_rows(db, c, 100, 160);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  insert_rows(db, c, 160, 200);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  sm3::sealer_detach(db.cat);
}

namespace {

/* The text of row a: of n bytes, n past 2,048 annexed, unlike others. */
std::string long_value(int32_t a, size_t n) {
  std::string v = "v" + std::to_string(a) + ":";
  v.resize(n, static_cast<char>('a' + a % 26));
  return v;
}

/* The RG keys of c's row groups its transaction sees, decoded. */
std::vector<sm3::rg_meta_t> rg_metas(col_db_t &db, uint64_t c) {
  std::vector<sm3::rg_meta_t> out;
  db.begin();
  std::shared_ptr<const sm3::table_def_t> def = sm3::cat_get_table(db.cat, c);
  std::vector<sm1::fileset_t> sets;
  REQUIRE(sm1::fileset_list(db.s, def->storeid, sets) == 0);
  for (const sm1::fileset_t &f : sets) {
    sm3::rg_meta_t m;
    REQUIRE(sm3::rg_meta_decode(f.payload, m) == 0);
    out.push_back(std::move(m));
  }
  db.commit();
  return out;
}

/* The annex files of every column store table of db's home, on disk. */
size_t annex_files(col_db_t &db) {
  size_t n = 0;
  for (const auto &e :
       std::filesystem::recursive_directory_iterator(db.path())) {
    n += e.is_regular_file() &&
         e.path().filename().string().find(".annex.") != std::string::npos;
  }
  return n;
}

/*
 * The rows of c's delta store alone, by a: true where b is an annex
 * pointer, which no delta row may hold.
 */
std::map<int32_t, bool> delta_annexed(col_db_t &db, uint64_t c) {
  std::map<int32_t, bool> out;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_delta(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
    sm2::annex_ptr_t p;
    std::string_view bytes;
    REQUIRE(sm2::datum_bytes(&sm2::type_text, -1, d[1], bytes) == 0);
    out[sm2::datum_to_int32(d[0])] = sm2::parse_annex_ptr(bytes, p);
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  return out;
}

/* Load rows from .. to - 1 of c with values, a bulk load, committed. */
void load_values(col_db_t &db, uint64_t c, int from, int to,
                 const std::function<std::string(int32_t)> &value) {
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE_MESSAGE(sm3::tbl_load_open(t, l) == 0, sm1::errmsg());
  for (int32_t a = from; a < to; a++) {
    row_t r(a, value(a));
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_load_add(l, r.d, r.null, id) == 0, sm1::errmsg());
  }
  REQUIRE_MESSAGE(sm3::tbl_load_close(l) == 0, std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  db.commit();
}

/* The rows c holds, a to its whole b, read in a transaction of db's. */
std::map<int32_t, std::string> whole(col_db_t &db, uint64_t c);

} // namespace

// Verify a column store table takes a value past 2,048 bytes on every
// write, and ADD COLUMN keeps its limit of 2,048 bytes for its missing
// value (../COLANNEX_PLAN.md §6), with row groups of 100 rows.
// 1. An insert and an update in the delta store of 2,049 bytes are
//    taken, and read back.
// 2. ADD COLUMN with a missing value of 2,049 bytes is refused with
//    SM_ERR_VALUETOOLONG.
TEST_CASE("a column store table takes a value past 2,048 bytes") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  row_t over(2, std::string(2049, 'o')), more(2, std::string(5000, 'm'));
  // 1. Taken.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  uint64_t id = 0;
  REQUIRE_MESSAGE(sm3::tbl_insert(t, over.d, over.null, id) == 0,
                  sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  CHECK(whole(db, c).at(2) == std::string(2049, 'o'));
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_update(t, id, more.d, more.null) == 0,
                  sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  CHECK(whole(db, c).at(2) == std::string(5000, 'm'));
  // 2. ADD COLUMN.
  db.begin();
  std::string missing = sm2::make_varlena(std::string(2049, 'm'));
  sm3::column_spec_t z{"z", sm2::type_text.code, -1, false};
  CHECK(sm3::add_column(db.ss, c, z, missing) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_VALUETOOLONG);
  REQUIRE(sm3::abort(db.ss) == 0);
}

// Verify a bulk load and the seal annex each value past 2,048 bytes,
// hold 2,048 bytes in place, and every value reads back whole
// (../COLANNEX_PLAN.md §6), with row groups of 100 rows.
// 1. Load 250 rows: every third of 3,000 + a bytes, a = 5 of 2,048,
//    a = 7 of 2,049, the rest short. Two row groups; 50 rows to the
//    delta store.
// 2. Each row group's RG key counts its annex's bytes: each annexed
//    value's length and 4. Two annex files are on disk: the delta's
//    rows' annex went at the commit, as its key was never put.
// 3. No delta row holds an annex pointer; every value reads back.
// 4. Insert 60 more rows, every other of 4,000 bytes, out of line in
//    the delta store; the seal makes a third row group of 100, and
//    every value reads back, after a restart too.
TEST_CASE("a bulk load and the seal annex long values") {
  col_db_t db(100, true);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  std::map<int32_t, std::string> want;
  auto value = [](int32_t a) {
    return a == 5       ? long_value(a, 2048)
           : a == 7     ? long_value(a, 2049)
           : a % 3 == 0 ? long_value(a, 3000 + a)
                        : "s" + std::to_string(a);
  };
  // 1. The load.
  load_values(db, c, 0, 250, value);
  for (int32_t a = 0; a < 250; a++) {
    want[a] = value(a);
  }
  auto metas = rg_metas(db, c);
  REQUIRE(metas.size() == 2);
  // 2. The annexes.
  for (size_t g = 0; g < 2; g++) {
    uint64_t expect = 0;
    for (int32_t a = 100 * g; a < 100 * (g + 1); a++) {
      if (value(a).size() > 2048) {
        expect += value(a).size() + 4;
      }
    }
    CHECK(metas[g].annex_bytes == expect);
  }
  CHECK(annex_files(db) == 2);
  // 3. Back.
  for (const auto &[a, annexed] : delta_annexed(db, c)) {
    CHECK_FALSE(annexed);
  }
  CHECK(whole(db, c) == want);
  // 4. Out of line in the delta store, then sealed.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int32_t a = 250; a < 310; a++) {
    want[a] = a % 2 ? long_value(a, 4000) : "s" + std::to_string(a);
    row_t r(a, want[a]);
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_insert(t, r.d, r.null, id) == 0, sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
  CHECK(seal(db.ss, c));
  CHECK(rg_metas(db, c).size() == 3);
  CHECK(whole(db, c) == want);
  db.reload();
  CHECK(whole(db, c) == want);
}

// Verify a bulk load into a temporary column store table leaves no
// annex file of the rows it puts in the delta store (ISSUE.md 1.9),
// with row groups of 100 rows.
// 1. Make temporary table t, and load 150 rows into it: every third
//    of 3,000 + a bytes, the rest short. One row group; 50 rows to the
//    delta store, whose annex file the load wrote and never put.
// 2. After the commit, one annex file is on disk: the row group's.
// 3. Every value reads back.
TEST_CASE("a temporary table's bulk load leaves no annex of its delta") {
  col_db_t db(100, true);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"b", sm2::type_text.code, -1, false}};
  uint64_t t = 0;
  REQUIRE(sm3::create_temp_table(db.ss, "t", cols, t, {.column_store = true}) ==
          0);
  db.commit();
  // 1. The load.
  auto value = [](int32_t a) {
    return a % 3 == 0 ? long_value(a, 3000 + a) : "s" + std::to_string(a);
  };
  load_values(db, t, 0, 150, value);
  std::map<int32_t, std::string> want;
  for (int32_t a = 0; a < 150; a++) {
    want[a] = value(a);
  }
  db.begin();
  std::vector<sm1::fileset_t> sets;
  REQUIRE(sm1::fileset_list(db.s, sm3::cat_get_table(db.ss, t)->storeid,
                            sets) == 0);
  CHECK(sets.size() == 1);
  db.commit();
  // 2. The annex files.
  CHECK(annex_files(db) == 1);
  // 3. Back.
  CHECK(whole(db, t) == want);
}

// Verify RG compaction copies each live annexed value into the next
// version's annex, an update of a row of a row group resolves the
// annex pointer it gives back, and elimination moves values, not
// pointers, into the delta store (../COLANNEX_PLAN.md §6).
// 1. Load 100 rows, every even one of 3,000 + a bytes: one row group.
// 2. Delete a = 0 .. 29, and compact: version 1 has its own annex, of
//    the 35 long values left; every value reads back.
// 3. Update a = 40 by its name, giving back b as the annex pointer the
//    scan read: the new delta row holds the value.
// 4. Eliminate version 1: no delta row holds an annex pointer, and
//    every value reads back.
TEST_CASE("RG compaction, an update and elimination of annexed values") {
  col_db_t db(100, true);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  auto value = [](int32_t a) {
    return a % 2 == 0 ? long_value(a, 3000 + a) : "s" + std::to_string(a);
  };
  // 1. One row group.
  load_values(db, c, 0, 100, value);
  std::map<int32_t, std::string> want;
  for (int32_t a = 30; a < 100; a++) {
    want[a] = value(a);
  }
  // 2. Compacted.
  delete_rows(db, c, 0, 30);
  auto [p0, id0] = where(db, c, 50);
  REQUIRE(compact(db.ss, c, rgv(p0)));
  auto metas = rg_metas(db, c);
  REQUIRE(metas.size() == 1);
  uint64_t expect = 0;
  for (const auto &[a, v] : want) {
    expect += v.size() > 2048 ? v.size() + 4 : 0;
  }
  CHECK(metas[0].annex_bytes == expect);
  CHECK(whole(db, c) == want);
  // 3. An update that gives the pointer back.
  auto [p1, id40] = where(db, c, 40);
  REQUIRE(p1.rg_id != 0);
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  std::string tuple;
  {
    sm3::scan_t *scan = nullptr;
    REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
    uint64_t id;
    std::string_view tv;
    while (sm3::tbl_scannxt(scan, id, tv) == 0) {
      if (id == id40) {
        tuple = std::string(tv);
      }
    }
    sm3::tbl_scanend(scan);
  }
  sm2::datum_t d[2];
  bool null[2];
  REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
  std::string_view bytes;
  REQUIRE(sm2::datum_bytes(&sm2::type_text, -1, d[1], bytes) == 0);
  sm2::annex_ptr_t ap;
  REQUIRE(sm2::parse_annex_ptr(bytes, ap));
  REQUIRE_MESSAGE(sm3::tbl_update_at(t, p1, id40, d, null) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  CHECK_FALSE(delta_annexed(db, c).at(40));
  CHECK(whole(db, c) == want);
  // 4. Eliminated.
  REQUIRE(eliminate(db.ss, c, rgv(where(db, c, 50).first)));
  CHECK(rg_metas(db, c).empty());
  for (const auto &[a, annexed] : delta_annexed(db, c)) {
    CHECK_FALSE(annexed);
  }
  CHECK(whole(db, c) == want);
}

// Verify a row group is full at its bytes in all, its annexed values'
// lengths included, before it is full in place (../COLANNEX_PLAN.md
// §6.1), and the commit's count queues the seal at it.
// 1. Set the bytes in all to 50,000; load 12 rows of 10,000 bytes:
//    row groups of 5 rows, then 2 rows to the delta store.
// 2. Insert 3 rows of 10,000 bytes: the delta holds 5, which the seal
//    takes whole, at its bytes in all.
TEST_CASE("a row group is full at its bytes in all") {
  col_db_t db(100);
  REQUIRE(sm3::cat_set_rg_total_bytes(db.cat, 50000) == 0);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. Full in all.
  load_values(db, c, 0, 12, [](int32_t a) { return long_value(a, 10000); });
  auto metas = rg_metas(db, c);
  REQUIRE(metas.size() == 2);
  CHECK(metas[0].rows == 5);
  CHECK(metas[1].rows == 5);
  CHECK(delta_annexed(db, c).size() == 2);
  // 2. The seal.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int32_t a = 12; a < 15; a++) {
    row_t r(a, long_value(a, 10000));
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_insert(t, r.d, r.null, id) == 0, sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
  CHECK(seal(db.ss, c));
  CHECK(rg_metas(db, c).size() == 3);
  CHECK(delta_annexed(db, c).empty());
  CHECK(whole(db, c).size() == 15);
}

namespace {

/* The rows c holds; see above. */
std::map<int32_t, std::string> whole(col_db_t &db, uint64_t c) {
  db.begin();
  auto out = whole_rows(db.ss, c);
  db.commit();
  return out;
}

} // namespace

namespace {

/* The rows deleted from version rv of c, as a new transaction sees them. */
uint32_t deletes_of(col_db_t &db, uint64_t c, rgv_t rv) {
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  uint32_t n = 0;
  REQUIRE(sm3::tbl_rg_deletes(t, rv.rg_id, rv.ver, n) == 0);
  sm3::tbl_close(t);
  db.commit();
  return n;
}

/* The rows of c a transaction of ss counts, by a scan. */
size_t count_in(sm3::session_t *ss, uint64_t c) {
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  size_t n = 0;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    n++;
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  return n;
}

} // namespace

// Verify each deleted row, and no other, has its flag, whatever the count of
// rows is.
// 1. Load R rows: with none deleted, there are no flags.
// 2. Delete every 7th row, the first 16, and the last.
// 3. Read the flags for R rows, and for 1, 7, 8, 9 and R - 3: each is
//    TY_VEC_NOTVALID for a deleted row, else 0, and ndead counts them.
TEST_CASE("the flags of a row group's deleted rows") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. No flags.
  load_rows(db, c, rg_n);
  const rgv_t rv = rgv(where(db, c, 500).first);
  auto flags = [&](uint32_t rows, uint32_t &ndead) {
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    std::vector<uint8_t> dead;
    REQUIRE(sm3::col_dead(t, rv.rg_id, rv.ver, rows, dead, ndead) == 0);
    sm3::tbl_close(t);
    db.commit();
    return dead;
  };
  uint32_t n = 0;
  CHECK(flags(rg_n, n).empty());
  CHECK(0 == n);
  // 2. The deletes: row a is at rno a.
  auto gone = [](uint32_t r) {
    return r < 16 || 0 == r % 7 || r == uint32_t(rg_n) - 1;
  };
  delete_rows(db, c, 0, 16);
  std::vector<uint64_t> ids;
  for (uint32_t r = 16; r < uint32_t(rg_n); r++) {
    if (gone(r)) {
      auto [place, id] = where(db, c, int(r));
      REQUIRE(place.rno == r);
      ids.push_back(id);
    }
  }
  delete_ids(db, c, ids);
  // 3. The flags.
  for (uint32_t rows : {uint32_t(rg_n), 1u, 7u, 8u, 9u, uint32_t(rg_n) - 3}) {
    const std::vector<uint8_t> got = flags(rows, n);
    REQUIRE(got.size() == rows);
    uint32_t want = 0, wrong = 0;
    for (uint32_t r = 0; r < rows; r++) {
      want += gone(r);
      wrong += got[r] != (gone(r) ? TY_VEC_NOTVALID : 0);
    }
    CHECK(0 == wrong);
    CHECK(want == n);
  }
}

// Verify a row group's deletes entry is versioned: a snapshot older than a
// delete counts the rows of its own time.
// 1. Load R rows, and delete a = 0 .. 149.
// 2. R (REPEATABLE READ) counts R - 150 rows.
// 3. Delete a = 150 .. 159: the entry counts 160.
// 4. R counts R - 150 still, and a new transaction R - 160.
TEST_CASE("a snapshot older than a delete reads the older deletes entry") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, some deleted.
  load_rows(db, c, rg_n);
  rgv_t rv = rgv(where(db, c, 500).first);
  REQUIRE(rv.rg_id != 0);
  delete_rows(db, c, 0, 150);
  CHECK(deletes_of(db, c, rv) == 150);
  // 2. R.
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(count_in(ss2, c) == size_t(rg_n - 150));
  // 3. More deletes.
  delete_rows(db, c, 150, 160);
  CHECK(deletes_of(db, c, rv) == 160);
  // 4. Each its own time.
  CHECK(count_in(ss2, c) == size_t(rg_n - 150));
  REQUIRE(sm3::commit(ss2) == 0);
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - 160));
  CHECK(rows.count(159) == 0);
  CHECK(rows.count(160) == 1);
  sm3::session_close(ss2);
}

// Verify an RG key decoded for some columns has the zonemaps of those alone,
// and every column's size and CRC.
// 1. Load R rows, and decode the RG key whole: a and b have zonemaps.
// 2. Decode it for b: b's zonemap is as before, a's is empty, and the _id
//    CG's is there.
// 3. Sizes, CRCs and the row count are the same.
TEST_CASE("an RG key decoded for some columns") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. Whole.
  load_rows(db, c, rg_n);
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  std::vector<sm1::fileset_t> sets;
  REQUIRE(sm1::fileset_list(sm3::session_sm1(db.ss), sm3::tbl_def(t).storeid,
                            sets) == 0);
  REQUIRE(sets.size() == 1);
  sm3::rg_meta_t all, some;
  REQUIRE(sm3::rg_meta_decode(sets[0].payload, all) == 0);
  REQUIRE(all.cols.size() == 3);
  // 2. For b.
  const std::vector<uint8_t> want{0, 1};
  REQUIRE(sm3::rg_meta_decode(sets[0].payload, some, &want) == 0);
  REQUIRE(some.cols.size() == 3);
  for (size_t i = 0; i < 3; i++) {
    const sm3::rg_col_t &x = all.cols[i], &y = some.cols[i];
    CHECK_FALSE(x.stats.min.empty());
    CHECK(y.stats.min == (y.attnum == 0 ? std::string() : x.stats.min));
    CHECK(y.stats.max == (y.attnum == 0 ? std::string() : x.stats.max));
    // 3. The rest.
    CHECK(x.attnum == y.attnum);
    CHECK(x.size == y.size);
    CHECK(x.crc == y.crc);
  }
  CHECK(some.rows == all.rows);
  sm3::tbl_close(t);
  db.commit();
}

// Verify a REPEATABLE READ writer of a row group that another transaction
// deleted another row of since its snapshot conflicts, and that a READ
// COMMITTED one keeps both deletes.
// 1. Load R rows. S1 (REPEATABLE READ) and S2 (READ COMMITTED) begin, and
//    each reads.
// 2. Another transaction deletes a = 10, and commits.
// 3. S1's delete of a = 20 fails with SM_ERR_CONFLICT.
// 4. S2's delete of a = 20 goes, and both rows are gone.
TEST_CASE("a writer of a row group another wrote since its snapshot") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  load_rows(db, c, rg_n);
  auto [p2, id2] = where(db, c, 20);
  // 1. Two writers.
  const sm1::xctlevel_t levels[2] = {sm1::xctlevel_t::repeatable_read,
                                     sm1::xctlevel_t::read_committed};
  sm3::session_t *ss[2] = {nullptr, nullptr};
  sm3::table_t *t[2] = {nullptr, nullptr};
  for (int i = 0; i < 2; i++) {
    REQUIRE(sm3::session_open(db.cat, db.open(), ss[i]) == 0);
    REQUIRE(sm3::begin(ss[i], levels[i]) == 0);
    CHECK(count_in(ss[i], c) == size_t(rg_n));
    REQUIRE(sm3::tbl_open(ss[i], c, sm1::SM_LOCKMODE_IX, t[i]) == 0);
  }
  // 2. The other row.
  delete_rows(db, c, 10, 11);
  // 3. At REPEATABLE READ.
  CHECK(sm3::tbl_delete_at(t[0], p2, id2) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  sm3::tbl_close(t[0]);
  REQUIRE(sm3::abort(ss[0]) == 0);
  // 4. At READ COMMITTED.
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t[1], p2, id2) == 0, sm1::errmsg());
  sm3::tbl_close(t[1]);
  REQUIRE_MESSAGE(sm3::commit(ss[1]) == 0, sm1::errmsg());
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - 2));
  CHECK(rows.count(10) == 0);
  CHECK(rows.count(20) == 0);
  CHECK(deletes_of(db, c, rgv(p2)) == 2);
  for (int i = 0; i < 2; i++) {
    sm3::session_close(ss[i]);
  }
}

// Verify READ COMMITTED writers of different rows of one row group go one
// after the other, and that no delete is lost.
// 1. Load R rows. S1 deletes a = 10, and stays open.
// 2. S2, on a thread, deletes a = 20: it waits for S1.
// 3. S1 deletes a = 20 too: it does not deadlock with S2, which waits
//    with no row's lock held.
// 4. S1 commits: S2 finds a = 20 gone, deletes a = 30, and commits.
// 5. The three rows are gone.
TEST_CASE("writers of one row group wait for each other") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  load_rows(db, c, rg_n);
  auto [p1, id1] = where(db, c, 10);
  auto [p2, id2] = where(db, c, 20);
  auto [p3, id3] = where(db, c, 30);
  REQUIRE(rgv(p1) == rgv(p2));
  sm3::session_t *ss[2] = {nullptr, nullptr};
  sm3::table_t *t[2] = {nullptr, nullptr};
  for (int i = 0; i < 2; i++) {
    REQUIRE(sm3::session_open(db.cat, db.open(), ss[i]) == 0);
    REQUIRE(sm3::begin(ss[i], sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm3::tbl_open(ss[i], c, sm1::SM_LOCKMODE_IX, t[i]) == 0);
  }
  // 1. S1.
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t[0], p1, id1) == 0, sm1::errmsg());
  // 2. S2 waits.
  std::atomic<bool> done{false};
  int first = 0, second = -1, end = -1;
  sm1::errnum_t e = sm1::SM_OK;
  std::thread other([&, p2 = p2, id2 = id2, p3 = p3, id3 = id3] {
    first = sm3::tbl_delete_at(t[1], p2, id2);
    e = first == 0 ? sm1::SM_OK : sm1::errnum();
    done = true;
    second = sm3::tbl_delete_at(t[1], p3, id3);
    sm3::tbl_close(t[1]);
    end = sm3::commit(ss[1]);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK_FALSE(done.load());
  // 3. S1, on the row S2 waits to delete.
  CHECK_MESSAGE(sm3::tbl_delete_at(t[0], p2, id2) == 0, sm1::errmsg());
  sm3::tbl_close(t[0]);
  // 4. S1 commits; S2 goes on.
  CHECK_MESSAGE(sm3::commit(ss[0]) == 0, sm1::errmsg());
  other.join();
  CHECK(first == -1);
  CHECK(e == sm1::SM_ERR_NOTFOUND);
  CHECK(second == 0);
  CHECK(end == 0);
  // 5. The rows.
  CHECK(deletes_of(db, c, rgv(p1)) == 3);
  CHECK(scan_rows(db, c).size() == size_t(rg_n - 3));
  for (int i = 0; i < 2; i++) {
    sm3::session_close(ss[i]);
  }
}

// Verify the deletes of a transaction follow its savepoints and its
// statements: a rollback takes back those made since, in memory and in the
// entry, and a statement does not see its own.
// 1. Load R rows. S deletes a = 1, then a = 2 and a = 3 under a savepoint
//    in one statement, each statement's reads without them.
// 2. Roll the savepoint back: a = 1 alone is gone, and a = 2 can be
//    deleted again.
// 3. In one statement, delete a = 4 twice: SM_ERR_SELFMODIFIED. An inner
//    statement deletes a = 5; the outer one deletes a = 6 after it.
// 4. Commit: a = 1, 2, 4, 5 and 6 are gone.
TEST_CASE("a transaction's deletes follow its savepoints and statements") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  load_rows(db, c, rg_n);
  std::vector<std::pair<sm3::place_t, uint64_t>> at;
  for (int a = 0; a < 7; a++) {
    at.push_back(where(db, c, a));
  }
  auto del = [&](int a) {
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    int rc = sm3::tbl_delete_at(t, at[a].first, at[a].second);
    sm1::errnum_t e = rc == 0 ? sm1::SM_OK : sm1::errnum();
    sm3::tbl_close(t);
    return e;
  };
  // 1. Two depths.
  db.begin();
  CHECK(del(1) == sm1::SM_OK);
  int depth = sm3::savepoint(db.ss);
  REQUIRE(depth >= 0);
  sm3::stmt_t outer, inner;
  REQUIRE(sm3::stmt_begin(db.ss, outer) == 0);
  CHECK(del(2) == sm1::SM_OK);
  CHECK(del(3) == sm1::SM_OK);
  CHECK(count_in(db.ss, c) == size_t(rg_n - 1));
  REQUIRE(sm3::stmt_end(db.ss, outer) == 0);
  CHECK(count_in(db.ss, c) == size_t(rg_n - 3));
  // 2. The rollback.
  REQUIRE(sm3::rollback(db.ss, depth) == 0);
  CHECK(count_in(db.ss, c) == size_t(rg_n - 1));
  CHECK(del(2) == sm1::SM_OK);
  CHECK(count_in(db.ss, c) == size_t(rg_n - 2));
  // 3. The statements.
  REQUIRE(sm3::stmt_begin(db.ss, outer) == 0);
  CHECK(del(4) == sm1::SM_OK);
  CHECK(del(4) == sm1::SM_ERR_SELFMODIFIED);
  REQUIRE(sm3::stmt_begin(db.ss, inner) == 0);
  CHECK(count_in(db.ss, c) == size_t(rg_n - 3));
  CHECK(del(5) == sm1::SM_OK);
  REQUIRE(sm3::stmt_end(db.ss, inner) == 0);
  CHECK(del(6) == sm1::SM_OK);
  REQUIRE(sm3::stmt_end(db.ss, outer) == 0);
  CHECK(count_in(db.ss, c) == size_t(rg_n - 5));
  // 4. Committed.
  db.commit();
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - 5));
  CHECK(rows.count(3) == 1);
  CHECK(rows.count(6) == 0);
  CHECK(deletes_of(db, c, rgv(at[0].first)) == 5);
}

// Verify a statement left open at a commit, or at a prepare, writes its
// deletes.
// 1. Load R rows.
// 2. In a statement, delete a = 1, and commit: it is gone.
// 3. In a statement, delete a = 2, and prepare; COMMIT PREPARED: it is
//    gone too.
TEST_CASE("an open statement's deletes are written at the commit") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, rg_n);
  for (int a = 1; a <= 2; a++) {
    auto [p, id] = where(db, c, a);
    sm3::session_t *ss = nullptr;
    REQUIRE(sm3::session_open(db.cat, db.open(), ss) == 0);
    REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
    REQUIRE(sm3::stmt_begin(ss) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    REQUIRE_MESSAGE(sm3::tbl_delete_at(t, p, id) == 0, sm1::errmsg());
    sm3::tbl_close(t);
    if (a == 1) {
      // 2. The commit.
      REQUIRE_MESSAGE(sm3::commit(ss) == 0, sm1::errmsg());
    } else {
      // 3. The prepare.
      REQUIRE_MESSAGE(sm3::prepare(ss, "open") == 0, sm1::errmsg());
      REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "open") == 0, sm1::errmsg());
    }
    sm3::session_close(ss);
    CHECK(scan_rows(db, c).count(a) == 0);
    CHECK(deletes_of(db, c, rgv(p)) == uint32_t(a));
  }
}

// Verify a REPEATABLE READ delete by _id that pins its row, and waits for
// the row group's holder, which deletes that row meanwhile, fails with
// SM_ERR_CONFLICT: it finds the row again after the wait.
// 1. Load R rows. S1 deletes a = 10, and stays open. S2 (REPEATABLE READ)
//    sees a = 20.
// 2. S2, on a thread, deletes a = 20 by its _id, with a pin: it waits for
//    the row group.
// 3. S1 deletes a = 20 too, with no deadlock, and commits: S2 fails with
//    SM_ERR_CONFLICT, not SM_ERR_NOTFOUND.
TEST_CASE("a pinned delete by _id of a row deleted while it waited") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. S1's delete, in flight.
  load_rows(db, c, rg_n);
  auto [p1, id1] = where(db, c, 10);
  auto [p, id] = where(db, c, 20);
  db.begin();
  sm3::table_t *t = nullptr, *t2 = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t, p1, id1) == 0, sm1::errmsg());
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(count_in(ss2, c) == size_t(rg_n));
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  // 2. S2's.
  int rc = 0;
  sm1::errnum_t e = sm1::SM_OK;
  std::atomic<bool> done{false};
  std::thread other([&, id = id] {
    sm3::pin_ref_t ref{};
    std::string_view old;
    rc = sm3::tbl_delete(t2, id, ref, old);
    e = rc == 0 ? sm1::SM_OK : sm1::errnum();
    sm3::unpin(ref);
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK_FALSE(done.load());
  // 3. S1.
  CHECK_MESSAGE(sm3::tbl_delete_at(t, p, id) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  other.join();
  CHECK(rc == -1);
  CHECK(e == sm1::SM_ERR_CONFLICT);
  sm3::tbl_close(t2);
  sm3::abort(ss2);
  sm3::session_close(ss2);
}

// Verify a write of a row deleted since fails: at
// REPEATABLE READ with a snapshot from before the delete, with
// SM_ERR_CONFLICT; at READ COMMITTED, with SM_ERR_NOTFOUND.
// 1. Load R rows; R (REPEATABLE READ) reads a = 7 and keeps its
//    name.
// 2. Another transaction deletes a = 7.
// 3. R's delete of a = 7 fails with SM_ERR_CONFLICT.
// 4. A READ COMMITTED delete at the same name fails with
//    SM_ERR_NOTFOUND.
TEST_CASE("a write of a row deleted since fails") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  load_rows(db, c, rg_n);
  auto [p7, id7] = where(db, c, 7);
  // 1. R, before the delete.
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(count_in(ss2, c) == size_t(rg_n));
  // 2. The delete.
  delete_rows(db, c, 7, 8);
  // 3. R's delete.
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  CHECK(sm3::tbl_delete_at(t2, p7, id7) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  sm3::tbl_close(t2);
  REQUIRE(sm3::abort(ss2) == 0);
  // 4. At READ COMMITTED.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  CHECK(sm3::tbl_delete_at(t, p7, id7) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  sm3::tbl_close(t);
  REQUIRE(sm3::abort(db.ss) == 0);
  CHECK(scan_rows(db, c).size() == size_t(rg_n - 1));
  sm3::session_close(ss2);
}

namespace {

/* Where row a is as ss's transaction sees it: (place, _id). */
std::pair<sm3::place_t, uint64_t> where_in(sm3::session_t *ss, uint64_t c,
                                           int32_t a) {
  std::pair<sm3::place_t, uint64_t> at{{UINT64_MAX, 0, 0}, 0};
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
    if (!null[0] && sm2::datum_to_int32(d[0]) == a) {
      at = {sm3::tbl_scan_place(scan), id};
    }
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  return at;
}

/*
 * The row groups a write of row a of c reaches, of a transaction that sees
 * it in row group seen: that one, and the one of its newest committed copy,
 * as ss, which has no transaction, finds it.
 */
std::set<uint64_t> reaches(sm3::session_t *ss, uint64_t c, uint64_t seen,
                           int32_t a) {
  REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
  std::set<uint64_t> out{seen, where_in(ss, c, a).first.rg_id};
  REQUIRE(sm3::commit(ss) == 0);
  out.erase(0); // the delta store
  out.erase(UINT64_MAX);
  return out;
}

/* Whether a and b share an element. */
bool overlap(const std::set<uint64_t> &a, const std::set<uint64_t> &b) {
  return std::any_of(a.begin(), a.end(),
                     [&](uint64_t x) { return b.count(x) != 0; });
}

/* Whether ss's transaction sees a row with a = a in c. */
bool sees(sm3::session_t *ss, uint64_t c, int32_t a) {
  return where_in(ss, c, a).first.rg_id != UINT64_MAX;
}

} // namespace

// Verify RG compaction writes the next version of a row group in
// place, with its live rows alone, and that a snapshot older than it
// still reads the version it saw.
// 1. Load R rows; R (REPEATABLE READ) counts them.
// 2. Delete a = 0 .. cut1 - 1, and compact: version 1 of the same row
//    group, of R - cut1 rows; a = cut1 is at rno 0.
// 3. R counts R still; a new transaction counts R - cut1.
TEST_CASE("RG compaction writes the next version of a row group") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R.
  load_rows(db, c, rg_n);
  rgv_t rv = rgv(where(db, c, 0).first);
  REQUIRE(rv.ver == 0);
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(count_in(ss2, c) == size_t(rg_n));
  // 2. The deletes, and the compaction.
  delete_rows(db, c, 0, cut1);
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  CHECK(compact(ss3, c, {rv}));
  auto [p, id] = where(db, c, cut1);
  CHECK(rgv(p) == rv + 1);
  CHECK(p.rg_id == rv.rg_id);
  CHECK(p.rno == 0);
  CHECK(row_groups(db, c) == 1);
  CHECK(rg_rows(db, c) == uint64_t(rg_n - cut1));
  // 3. Each snapshot, its version.
  CHECK(count_in(ss2, c) == size_t(rg_n));
  REQUIRE(sm3::commit(ss2) == 0);
  CHECK(scan_rows(db, c).size() == size_t(rg_n - cut1));
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a REPEATABLE READ writer whose snapshot is older than two
// compactions deletes the right row, at its newest place, and does
// not see it afterwards.
// 1. Load R rows, and delete a = 0 .. cut1 - 1; R (REPEATABLE READ)
//    finds a = R/2 at rno R/2 of version 0.
// 2. Compact; delete a = cut1 ..
//    cut2 - 1 and compact again: version 2 holds a = R/2 at rno
//    R/2 - cut2.
// 3. R deletes a = R/2 by its old place: R no longer sees it, and
//    sees a = R/2 - 1 and a = R/2 + 1.
// 4. R commits: a new transaction counts R - cut2 - 1 rows, without
//    a = R/2.
TEST_CASE("a writer older than two compactions deletes the right row") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R's name for a = R/2.
  const int mid = rg_n / 2;
  load_rows(db, c, rg_n);
  delete_rows(db, c, 0, cut1);
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p0, id0] = where_in(ss2, c, mid);
  REQUIRE(p0.ver == 0);
  REQUIRE(p0.rno == uint32_t(mid));
  // 2. Two compactions.
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  CHECK(compact(ss3, c, {rgv(p0)}));
  delete_rows(db, c, cut1, cut2);
  CHECK(compact(ss3, c, {rgv(p0) + 1}));
  auto [p2, id2] = where(db, c, mid);
  CHECK(rgv(p2) == rgv(p0) + 2);
  CHECK(p2.rno == uint32_t(mid - cut2));
  CHECK(id2 == id0);
  // 3. R's delete, by its old place.
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t2, p0, id0) == 0, sm1::errmsg());
  sm3::tbl_close(t2);
  CHECK_FALSE(sees(ss2, c, mid));
  CHECK(sees(ss2, c, mid - 1));
  CHECK(sees(ss2, c, mid + 1));
  CHECK(count_in(ss2, c) == size_t(rg_n - cut1 - 1));
  // 4. Committed.
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - cut2 - 1));
  CHECK(rows.count(mid) == 0);
  CHECK(rows.count(mid + 1) == 1);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify two writers of one row, of snapshots on each side of a
// compaction, meet at the row's newest place: the second fails.
// 1. Load R rows; R (REPEATABLE READ) finds a = 3R/10.
// 2. Delete a = 0 .. cut1 - 1, and compact.
// 3. W, newer, deletes a = 3R/10 at its newest place, and commits.
// 4. R's delete of a = 3R/10 by its old place fails with
//    SM_ERR_CONFLICT.
TEST_CASE("writers of a row on each side of a compaction conflict") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R.
  const int a = rg_n * 3 / 10;
  load_rows(db, c, rg_n);
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p0, id0] = where_in(ss2, c, a);
  // 2. The compaction.
  delete_rows(db, c, 0, cut1);
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  CHECK(compact(ss3, c, {rgv(p0)}));
  // 3. W.
  delete_rows(db, c, a, a + 1);
  // 4. R.
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  CHECK(sm3::tbl_delete_at(t2, p0, id0) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  sm3::tbl_close(t2);
  sm3::abort(ss2);
  CHECK(scan_rows(db, c).size() == size_t(rg_n - cut1 - 1));
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a row group job sees the deletes of its own transaction that are
// not written yet, those of the statement that runs (ISSUE.md 1.42).
// 1. Load R rows: one row group. For each job, compaction and then
//    elimination of the version it made:
// 2. In a statement, delete a row, and run the job in that statement.
// 3. The row is gone, in the statement after it and after the commit.
TEST_CASE("a row group job sees the deletes of the running statement") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, rg_n);
  int gone = 0;
  for (auto job : {sm3::tbl_compact_rg, sm3::tbl_eliminate_rg}) {
    // 2. The delete, and the job.
    const int a = 50 + gone;
    auto [p, id] = where(db, c, a);
    REQUIRE(p.rg_id != 0);
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    REQUIRE(sm3::stmt_begin(db.ss) == 0);
    REQUIRE(sm3::tbl_delete_at(t, p, id) == 0);
    bool done = false;
    REQUIRE_MESSAGE(job(t, p.rg_id, p.ver, done) == 0, sm1::errmsg());
    CHECK(done);
    gone++;
    // 3. The row.
    REQUIRE(sm3::stmt_begin(db.ss) == 0);
    CHECK(count_in(db.ss, c) == size_t(rg_n - gone));
    sm3::tbl_close(t);
    db.commit();
    auto rows = scan_rows(db, c);
    CHECK(rows.size() == size_t(rg_n - gone));
    CHECK(rows.count(a) == 0);
  }
  CHECK(row_groups(db, c) == 0);
}

// Verify a queue that is never empty holds back neither the job of a table
// that was locked nor a cleanup (ISSUE.md 1.44).
// 1. With row groups of 100 rows, insert 100 rows into a, and load 100
//    into c, one row group. Attach a sealer. Each seal of the sealer
//    queues table b again first, so its queue is never empty.
// 2. S2 locks a. Queue a's seal, and wait until the sealer tried it.
// 3. Delete 20 rows of c, which queues its compaction.
// 4. S2 ends: a is sealed, and the deletes entry of c's old version goes,
//    while b is still queued.
TEST_CASE("a busy sealer still tries a locked table and the cleanups") {
  col_db_t db(100);
  db.begin();
  uint64_t a = make(db, "a", true);
  uint64_t b = make(db, "b", true);
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, the sealer, and b, queued again and again.
  insert_rows(db, a, 0, 100);
  load_rows(db, c, 100);
  const rgv_t old = rgv(where(db, c, 50).first);
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  std::atomic<bool> busy = true;
  std::atomic<int> seals = 0;
  sm3::sealer_test_before_seal(db.cat, [&, cat = db.cat] {
    seals++;
    if (busy) {
      sm3::sealer_enqueue(cat, b);
    }
    return 0;
  });
  // Poll done for 20 seconds; whether it came true.
  auto within = [](const std::function<bool()> &done) {
    for (int i = 0; i < 2000; i++) {
      if (done()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
  };
  sm3::sealer_enqueue(db.cat, b);
  // 2. The lock, and a's seal: the queue holds a and b at most, so the
  //    third seal from here comes after a's.
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, a, sm1::SM_LOCKMODE_EX, t2) == 0);
  sm3::sealer_enqueue(db.cat, a);
  const int from = seals;
  CHECK(within([&] { return seals >= from + 4; }));
  // 3. The deletes.
  delete_rows(db, c, 0, 20);
  // 4. The lock goes.
  sm3::tbl_close(t2);
  REQUIRE(sm3::commit(ss2) == 0);
  CHECK(within([&] { return row_groups(db, a) == 1; }));
  CHECK(within([&] { return deletes_of(db, c, old) == 0; }));
  CHECK(rgv(where(db, c, 50).first) == old + 1);
  busy = false;
  sm3::sealer_wait_idle(db.cat);
  sm3::sealer_detach(db.cat);
  sm3::session_close(ss2);
}

namespace {

/* Clean up old version rv of c in a transaction of its own; done. */
bool cleanup(sm3::session_t *ss, uint64_t c, rgv_t rv) {
  REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  bool done = false;
  REQUIRE_MESSAGE(sm3::tbl_cleanup(t, rv.rg_id, rv.ver, done) == 0,
                  sm1::errmsg());
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss) == 0);
  return done;
}

} // namespace

// Verify the deletes entry of an old version goes once no snapshot sees
// the version, and not before, a bit an old writer put there with it.
// 1. Load R rows, and delete a = 0 .. cut1 - 1; R (REPEATABLE READ)
//    finds a = R/2.
// 2. Compact: version 0's entry keeps cut1 rows. R deletes a = R/2 by
//    its old place: a bit in version 0's entry too.
// 3. The cleanup of version 0 waits while R's snapshot sees it.
// 4. R commits: the cleanup erases version 0's entry of cut1 + 1, and
//    the rows are as they were.
TEST_CASE("an old version's deletes entry goes once no snapshot sees it") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R.
  load_rows(db, c, rg_n);
  delete_rows(db, c, 0, cut1);
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p0, id0] = where_in(ss2, c, rg_n / 2);
  // 2. The compaction; R's delete.
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  CHECK(compact(ss3, c, {rgv(p0)}));
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t2, p0, id0) == 0, sm1::errmsg());
  sm3::tbl_close(t2);
  // 3. Not yet.
  CHECK_FALSE(cleanup(ss3, c, rgv(p0)));
  CHECK(deletes_of(db, c, rgv(p0)) == uint32_t(cut1));
  // 4. Now.
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
  CHECK(deletes_of(db, c, rgv(p0)) == uint32_t(cut1 + 1));
  CHECK(cleanup(ss3, c, rgv(p0)));
  CHECK(deletes_of(db, c, rgv(p0)) == 0);
  CHECK(deletes_of(db, c, rgv(p0) + 1) == 1);
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - cut1 - 1));
  CHECK(rows.count(rg_n / 2) == 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

namespace {

/* Compact c's row group three times, from its version 0: version 3. */
rgv_t to_version3(col_db_t &db, sm3::session_t *ss, uint64_t c) {
  rgv_t rv = rgv(where(db, c, rg_n - 1).first);
  REQUIRE(rv.ver == 0);
  // R rows, then less a fifth each time: R - cut3 rows at version 3.
  delete_rows(db, c, 0, cut1);
  REQUIRE(compact(ss, c, rv));
  delete_rows(db, c, cut1, cut2);
  REQUIRE(compact(ss, c, rv + 1));
  delete_rows(db, c, cut2, cut3);
  REQUIRE(compact(ss, c, rv + 2));
  return rv + 3;
}

/* Update row a of c in ss's transaction, by place p and _id id. */
int update_at(sm3::session_t *ss, uint64_t c, sm3::place_t p, uint64_t id,
              int32_t a, const char *b) {
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r(a, b);
  int rc = sm3::tbl_update_at(t, p, id, r.d, r.null);
  sm3::tbl_close(t);
  return rc;
}

} // namespace

// Verify elimination puts a version 3's live rows into the delta
// store, and that writers of snapshots older than it write the row
// there, or fail where it changed since.
// 1. Load R rows, and compact three times: version 3, of R - cut3
//    rows, a = cut3 .. R - 1. R and R2 (REPEATABLE READ) see it.
// 2. Compact version 3: it is eliminated, its R - cut3 live rows in
//    the delta store. W updates a = 6R/10 there, and commits.
// 3. R2's update of a = 6R/10 fails with SM_ERR_CONFLICT. R reads
//    version 3 still. R deletes a = R/2 by its old place: R no longer
//    sees it.
// 4. R commits: a new transaction finds no row group, R - cut3 - 1
//    rows, in the delta store, and W's a = 6R/10.
// 5. No snapshot sees version 3: the cleanup erases its deletes entry,
//    which R's delete made.
TEST_CASE("an RR writer older than an elimination writes the moved-in row") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. Version 3; R and R2.
  const int a5 = rg_n / 2, a6 = rg_n * 6 / 10;
  load_rows(db, c, rg_n);
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  rgv_t v3 = to_version3(db, ss3, c);
  sm3::session_t *ss2 = nullptr, *ss4 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss4) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm3::begin(ss4, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p5, id5] = where_in(ss2, c, a5);
  auto [p6, id6] = where_in(ss4, c, a6);
  REQUIRE(rgv(p5) == v3);
  REQUIRE(rgv(p6) == v3);
  // 2. The elimination; W's update.
  CHECK(compact(ss3, c, v3));
  db.begin();
  REQUIRE_MESSAGE(update_at(db.ss, c, {}, id6, a6, "w") == 0, sm1::errmsg());
  db.commit();
  CHECK(row_groups(db, c) == 0);
  CHECK(where(db, c, a5).first.rg_id == 0);
  // 3. R2, before R holds the row group; R.
  CHECK(update_at(ss4, c, p6, id6, a6, "r2") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  sm3::abort(ss4);
  CHECK(count_in(ss2, c) == size_t(rg_n - cut3));
  sm3::table_t *t2 = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t2, p5, id5) == 0, sm1::errmsg());
  sm3::tbl_close(t2);
  CHECK_FALSE(sees(ss2, c, a5));
  CHECK(sees(ss2, c, a5 + 1));
  CHECK(count_in(ss2, c) == size_t(rg_n - cut3 - 1));
  // 4. Committed.
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - cut3 - 1));
  CHECK(rows.count(a5) == 0);
  CHECK(rows[a6] == "w");
  CHECK(row_groups(db, c) == 0);
  // 5. The cleanup.
  CHECK(deletes_of(db, c, v3) > 0);
  CHECK(cleanup(ss3, c, v3));
  CHECK(deletes_of(db, c, v3) == 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
  sm3::session_close(ss4);
}

// Verify a write of a moved-in row, interrupted harmlessly as it waits to
// hide the row's old version, is whole: the row is not seen twice, nor a
// deleted one still (ISSUE.md 1.43).
// 1. Load R rows and compact to version 3. W and H (REPEATABLE READ) see
//    it. Compact version 3 away: its rows are in the delta store.
// 2. H deletes a = R/2 by its old place, which locks the row group.
// 3. A thread running W updates, or deletes, a = 6R/10 by its _id: it
//    writes the delta row, and waits for the row group to hide the old.
// 4. Interrupt the thread 3 times; the host's stop function says go on:
//    the call has not returned.
// 5. H aborts: the call succeeds. W sees the row once with its new value,
//    or not at all.
TEST_CASE("a write that hides an old version goes on past an interrupt") {
  for (bool update : {true, false}) {
    CAPTURE(update);
    col_db_t db;
    db.begin();
    uint64_t c = make(db, "c", true);
    db.commit();
    // 1. Version 3, seen by W and H; then eliminated.
    const int a5 = rg_n / 2, a6 = rg_n * 6 / 10;
    load_rows(db, c, rg_n);
    sm3::session_t *job = nullptr, *w = nullptr, *h = nullptr;
    REQUIRE(sm3::session_open(db.cat, db.open(), job) == 0);
    REQUIRE(sm3::session_open(db.cat, db.open(), w) == 0);
    REQUIRE(sm3::session_open(db.cat, db.open(), h) == 0);
    rgv_t v3 = to_version3(db, job, c);
    REQUIRE(sm3::begin(w, sm1::xctlevel_t::repeatable_read) == 0);
    REQUIRE(sm3::begin(h, sm1::xctlevel_t::repeatable_read) == 0);
    auto [p5, id5] = where_in(h, c, a5);
    uint64_t id6 = where_in(w, c, a6).second;
    REQUIRE(compact(job, c, v3));
    // 2. H holds the row group.
    sm3::table_t *th = nullptr, *tw = nullptr;
    REQUIRE(sm3::tbl_open(h, c, sm1::SM_LOCKMODE_IX, th) == 0);
    REQUIRE_MESSAGE(sm3::tbl_delete_at(th, p5, id5) == 0, sm1::errmsg());
    sm3::tbl_close(th);
    // 3. W's write.
    sm_set_stop_fn([] {
      sm_take(1);
      return false;
    });
    REQUIRE(sm3::tbl_open(w, c, sm1::SM_LOCKMODE_IX, tw) == 0);
    std::promise<sm_thread_ref_t> who;
    std::atomic<bool> returned{false};
    int rc = -2;
    std::string why;
    std::thread t([&] {
      who.set_value(sm_thread_self());
      row_t r(a6, "w");
      rc = update ? sm3::tbl_update(tw, id6, r.d, r.null)
                  : sm3::tbl_delete(tw, id6);
      why = sm1::errmsg();
      returned = true;
    });
    // 4. The interrupts.
    sm_thread_ref_t waiter = who.get_future().get();
    for (int i = 0; i < 3; i++) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      sm_interrupt(waiter, 1);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_FALSE(returned);
    // 5. H goes.
    sm3::abort(h);
    t.join();
    sm_set_stop_fn(nullptr);
    CHECK_MESSAGE(rc == 0, why);
    sm3::tbl_close(tw);
    CHECK(sees(w, c, a6) == update);
    CHECK(count_in(w, c) == size_t(rg_n - cut3 - (update ? 0 : 1)));
    REQUIRE_MESSAGE(sm3::commit(w) == 0, sm1::errmsg());
    auto rows = scan_rows(db, c);
    CHECK(rows.size() == size_t(rg_n - cut3 - (update ? 0 : 1)));
    CHECK(rows.count(a6) == (update ? 1 : 0));
    sm3::session_close(job);
    sm3::session_close(w);
    sm3::session_close(h);
  }
}

// Verify the one order of locks a writer older than an elimination can
// invert, the row's before the row group's, costs a deadlock that sm1 ends,
// and nothing else (../COLSTORE.md section 9.1, ISSUE.md 1.43).
// 1. Load R rows and compact to version 3. W and H (REPEATABLE READ) see
//    it. Compact version 3 away: its rows are in the delta store.
// 2. H deletes a = R/2 by its old place, which locks the row group.
// 3. A thread running W deletes a = 6R/10 by its _id: it holds the row, and
//    waits for the row group.
// 4. H deletes a = 6R/10 by its old place, and so waits for the row. One
//    of the two fails with SM_ERR_DEADLOCK, and the other's delete goes.
// 5. The one left commits: its rows are gone, and only its.
TEST_CASE("a row group locked after its row is a deadlock that sm1 ends") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. Version 3, seen by W and H; then eliminated.
  const int a5 = rg_n / 2, a6 = rg_n * 6 / 10;
  load_rows(db, c, rg_n);
  sm3::session_t *job = nullptr, *w = nullptr, *h = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), job) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), w) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), h) == 0);
  rgv_t v3 = to_version3(db, job, c);
  REQUIRE(sm3::begin(w, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm3::begin(h, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p5, id5] = where_in(h, c, a5);
  auto [p6, id6] = where_in(h, c, a6);
  const uint64_t row6 = id6;
  CHECK(where_in(w, c, a6).second == id6);
  REQUIRE(compact(job, c, v3));
  // 2. H holds the row group.
  sm3::table_t *th = nullptr, *tw = nullptr;
  REQUIRE(sm3::tbl_open(h, c, sm1::SM_LOCKMODE_IX, th) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(th, p5, id5) == 0, sm1::errmsg());
  // 3. W holds the row.
  REQUIRE(sm3::tbl_open(w, c, sm1::SM_LOCKMODE_IX, tw) == 0);
  int rc_w = -2, err_w = 0;
  std::thread t([&] {
    rc_w = sm3::tbl_delete(tw, row6);
    err_w = sm1::errnum();
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  // 4. The cycle.
  int rc_h = sm3::tbl_delete_at(th, p6, id6);
  int err_h = sm1::errnum();
  if (rc_h != 0) {
    // H's end lets W go on.
    sm3::tbl_close(th);
    sm3::abort(h);
  }
  t.join();
  CHECK((rc_h == 0) != (rc_w == 0));
  CHECK((rc_h == 0 ? err_w : err_h) == sm1::SM_ERR_DEADLOCK);
  sm3::tbl_close(tw);
  // 5. The one left.
  if (rc_h == 0) {
    sm3::tbl_close(th);
    sm3::abort(w);
    REQUIRE_MESSAGE(sm3::commit(h) == 0, sm1::errmsg());
  } else {
    REQUIRE_MESSAGE(sm3::commit(w) == 0, sm1::errmsg());
  }
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - cut3 - (rc_h == 0 ? 2 : 1)));
  CHECK(rows.count(a6) == 0);
  CHECK(rows.count(a5) == (rc_h == 0 ? 0 : 1));
  sm3::session_close(job);
  sm3::session_close(w);
  sm3::session_close(h);
}

// Verify a writer by _id alone, as digres names a row it has not
// just scanned, hides the row from its own reads of the version its
// snapshot sees, after a compaction and after an elimination.
// 1. Load R rows, and delete a = 0 .. cut1 - 1; R (REPEATABLE READ)
//    sees version 0. Compact into version 1.
// 2. R deletes a = R/2 by its _id: R no longer sees it, and counts
//    R - cut1 - 1 rows.
// 3. R2 (REPEATABLE READ) sees version 3, after two more
//    compactions; version 3 is eliminated. R2 updates a = 6R/10 by
//    its _id: R2 counts R - cut3 - 1 rows, and a = 6R/10 once.
TEST_CASE("a writer by _id older than a compaction hides the row it wrote") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. R; version 1.
  const int a5 = rg_n / 2, a6 = rg_n * 6 / 10;
  load_rows(db, c, rg_n);
  delete_rows(db, c, 0, cut1);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr, *ss4 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss4) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p5, id5] = where_in(ss2, c, a5);
  REQUIRE(p5.ver == 0);
  REQUIRE(compact(ss3, c, rgv(p5)));
  // 2. R's delete by _id.
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete(t, id5) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  CHECK_FALSE(sees(ss2, c, a5));
  CHECK(count_in(ss2, c) == size_t(rg_n - cut1 - 1));
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
  // 3. R2; version 3, eliminated; R2's update by _id.
  delete_rows(db, c, cut1, cut2);
  REQUIRE(compact(ss3, c, rgv(p5) + 1));
  delete_rows(db, c, cut2, cut3);
  REQUIRE(compact(ss3, c, rgv(p5) + 2));
  REQUIRE(sm3::begin(ss4, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p6, id6] = where_in(ss4, c, a6);
  REQUIRE(rgv(p6) == rgv(p5) + 3);
  CHECK(count_in(ss4, c) == size_t(rg_n - cut3 - 1));
  REQUIRE(compact(ss3, c, rgv(p5) + 3));
  REQUIRE(row_groups(db, c) == 0);
  REQUIRE(sm3::tbl_open(ss4, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r(a6, "r2");
  REQUIRE_MESSAGE(sm3::tbl_update(t, id6, r.d, r.null) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  CHECK(count_in(ss4, c) == size_t(rg_n - cut3 - 1));
  REQUIRE_MESSAGE(sm3::commit(ss4) == 0, sm1::errmsg());
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - cut3 - 1));
  CHECK(rows[a6] == "r2");
  sm3::session_close(ss2);
  sm3::session_close(ss3);
  sm3::session_close(ss4);
}

// Verify a delete and an update by _id alone of rows of a row group,
// in one statement, write once each, as digres's DELETE ... WHERE _id
// = n does: no bit at the place just written, whose bit
// the statement does not see yet.
// 1. Load 100 rows: one row group.
// 2. In a statement, delete a = 5 and update a = 6 by their _ids.
// 3. Commit: 99 rows, a = 6 updated.
TEST_CASE("a write by _id in a statement marks its row once") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, 100);
  uint64_t id5 = where(db, c, 5).second;
  uint64_t id6 = where(db, c, 6).second;
  // 2. The statement.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::stmt_begin(db.ss) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete(t, id5) == 0, sm1::errmsg());
  row_t r6(6, "u");
  REQUIRE_MESSAGE(sm3::tbl_update(t, id6, r6.d, r6.null) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  // 3. Once each.
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == 99);
  CHECK(rows.count(5) == 0);
  CHECK(rows[6] == "u");
}

// Verify the sealer's first pass finds an old version whose cleanup
// a restart lost, and cleans it up.
// 1. Load R rows; delete a = 0 .. cut1 - 1, and compact with no
//    sealer attached: version 0's entry keeps its cut1 rows, and no
//    cleanup is queued, as after a restart.
// 2. Attach a sealer: its first pass finds version 0, and the cleanup
//    erases its deletes entry.
TEST_CASE("the sealer's first pass cleans up an old version a restart left") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. Version 0 left.
  load_rows(db, c, rg_n);
  rgv_t v0 = rgv(where(db, c, rg_n / 2).first);
  delete_rows(db, c, 0, cut1);
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(compact(ss3, c, v0));
  REQUIRE(deletes_of(db, c, v0) == uint32_t(cut1));
  // 2. The sealer; the cleanup comes within a pass or two.
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  uint32_t left = deletes_of(db, c, v0);
  for (int i = 0; i < 100 && left != 0; i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    left = deletes_of(db, c, v0);
  }
  CHECK(left == 0);
  CHECK(scan_rows(db, c).size() == size_t(rg_n - cut1));
  sm3::sealer_detach(db.cat);
  sm3::session_close(ss3);
}

// Verify the cleanup of an old version waits for a prepared writer of
// its row group across a restart, whose snapshot no longer holds the
// watermark back, and does not block on its write of the entry.
// 1. Load R rows, and delete a = 0 .. cut1 - 1; R (REPEATABLE READ)
//    finds a = R/2. Compact: version 1.
// 2. R deletes a = R/2 by its old place, a bit in version 0's entry
//    too, and prepares. Restart.
// 3. The cleanup of version 0 gives up while R is prepared.
// 4. COMMIT PREPARED: the cleanup erases version 0's entry;
//    R - cut1 - 1 rows.
TEST_CASE("the cleanup waits for a prepared writer across a restart") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. R; version 1.
  load_rows(db, c, rg_n);
  delete_rows(db, c, 0, cut1);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p0, id0] = where_in(ss2, c, rg_n / 2);
  REQUIRE(compact(ss3, c, rgv(p0)));
  // 2. R's delete, prepared; the restart.
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t, p0, id0) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  REQUIRE_MESSAGE(sm3::prepare(ss2, "gc") == 0, sm1::errmsg());
  sm3::session_close(ss2);
  sm3::session_close(ss3);
  db.reload();
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  // 3. Not while R is prepared.
  CHECK_FALSE(cleanup(ss3, c, rgv(p0)));
  CHECK(deletes_of(db, c, rgv(p0)) == uint32_t(cut1));
  // 4. Now.
  REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "gc") == 0, sm1::errmsg());
  CHECK(cleanup(ss3, c, rgv(p0)));
  CHECK(deletes_of(db, c, rgv(p0)) == 0);
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - cut1 - 1));
  CHECK(rows.count(rg_n / 2) == 0);
  sm3::session_close(ss3);
}

// Verify a writer older than an elimination, whose update writes the
// new value out of line, still hides the row it updated from its own
// reads of the eliminated version: the write of the value's TOAST
// chunks, after the row's, does not lose sm1's word that the write
// went over a moved-in version.
// 1. Row groups of 100 rows, TOAST on; load 100 rows. R (REPEATABLE
//    READ) finds a = 5 at its place in version 0.
// 2. Eliminate version 0: its rows are in the delta store.
// 3. R updates a = 5 by its place, b 2,000 bytes: R counts 100 rows,
//    a = 5 once, with the new b.
// 4. R commits: 100 rows, a = 5 with the new b.
TEST_CASE("an older writer's update out of line over a moved-in row") {
  col_db_t db(100, true);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R.
  load_rows(db, c, 100);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p5, id5] = where_in(ss2, c, 5);
  REQUIRE(p5.rg_id != 0);
  // 2. The elimination.
  REQUIRE(eliminate(ss3, c, rgv(p5)));
  REQUIRE(row_groups(db, c) == 0);
  // 3. R's update, out of line.
  const std::string big(2000, 'x');
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r(5, big);
  REQUIRE_MESSAGE(sm3::tbl_update_at(t, p5, id5, r.d, r.null) == 0,
                  sm1::errmsg());
  sm3::tbl_close(t);
  CHECK(count_in(ss2, c) == 100);
  // 4. Committed.
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
  db.begin(sm1::xctlevel_t::repeatable_read);
  auto rows = whole_rows(db.ss, c);
  db.commit();
  CHECK(rows.size() == 100);
  CHECK(rows[5] == big);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a REPEATABLE READ writer whose snapshot is older than the
// seal of a row no longer sees the row after it deletes it, as after
// any delete, and sees an update's new version once.
// 1. Row groups of 100 rows; insert 100 rows one at a time: all in
//    the delta store. R (REPEATABLE READ) counts 100.
// 2. The seal: one row group of the 100 rows.
// 3. R deletes a = 5 by its _id: R counts 99, without a = 5.
// 4. R updates a = 6 by its _id: R counts 99, a = 6 once.
// 5. R commits: 99 rows, a = 6 updated.
TEST_CASE("a writer older than the seal no longer sees the row it deleted") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R.
  insert_rows(db, c, 0, 100);
  uint64_t id5 = where(db, c, 5).second;
  uint64_t id6 = where(db, c, 6).second;
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(count_in(ss2, c) == 100);
  // 2. The seal.
  REQUIRE(seal(ss3, c));
  REQUIRE(where(db, c, 5).first.rg_id != 0);
  // 3. R's delete.
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete(t, id5) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  CHECK_FALSE(sees(ss2, c, 5));
  CHECK(count_in(ss2, c) == 99);
  // 4. R's update.
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r6(6, "r");
  REQUIRE_MESSAGE(sm3::tbl_update(t, id6, r6.d, r6.null) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  CHECK(count_in(ss2, c) == 99);
  // 5. Committed.
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == 99);
  CHECK(rows.count(5) == 0);
  CHECK(rows[6] == "r");
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a delete whose statement's snapshot is older than the seal of
// its row goes through in that statement, at READ COMMITTED and at
// REPEATABLE READ: it is the row's one change in the statement, and
// leaves nothing in the delta store (dg issue 42).
// 1. Row groups of 100 rows; insert 100 rows one at a time: all in
//    the delta store. W begins a statement, and counts 100.
// 2. The seal: one row group of the 100 rows.
// 3. W deletes a = 5 by its _id; the statement counts 100 still, and
//    its second delete of the row is SM_ERR_SELFMODIFIED.
// 4. W's next statement counts 99, without a = 5.
// 5. W commits: 99 rows, each read whole, without a = 5.
TEST_CASE("a statement older than the seal deletes a row the seal took") {
  for (sm1::xctlevel_t level :
       {sm1::xctlevel_t::read_committed, sm1::xctlevel_t::repeatable_read}) {
    CAPTURE(static_cast<int>(level));
    col_db_t db(100);
    db.begin();
    uint64_t c = make(db, "c", true);
    db.commit();
    // 1. The rows; W.
    insert_rows(db, c, 0, 100);
    uint64_t id5 = where(db, c, 5).second;
    sm3::session_t *w = nullptr, *ss3 = nullptr;
    REQUIRE(sm3::session_open(db.cat, db.open(), w) == 0);
    REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
    REQUIRE(sm3::begin(w, level) == 0);
    REQUIRE(sm3::stmt_begin(w) == 0);
    CHECK(count_in(w, c) == 100);
    // 2. The seal.
    REQUIRE(seal(ss3, c));
    // 3. W's delete.
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(w, c, sm1::SM_LOCKMODE_IX, t) == 0);
    CHECK_MESSAGE(sm3::tbl_delete(t, id5) == 0, sm1::errmsg());
    CHECK(count_in(w, c) == 100);
    CHECK(sm3::tbl_delete(t, id5) == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_SELFMODIFIED);
    sm3::tbl_close(t);
    // 4. The next statement.
    REQUIRE(sm3::stmt_begin(w) == 0);
    CHECK(count_in(w, c) == 99);
    CHECK_FALSE(sees(w, c, 5));
    // 5. Committed.
    REQUIRE_MESSAGE(sm3::commit(w) == 0, sm1::errmsg());
    auto rows = scan_rows(db, c);
    CHECK(rows.size() == 99);
    CHECK(rows.count(5) == 0);
    sm3::session_close(w);
    sm3::session_close(ss3);
  }
}

// Verify a writer of a row that a newer version dropped, deleted or
// updated since its snapshot, fails as over another's delete: at
// REPEATABLE READ with SM_ERR_CONFLICT, at READ COMMITTED with
// SM_ERR_NOTFOUND for a delete since and SM_ERR_UPDATED for an
// update since.
// 1. Row groups of 100 rows; load 100. R (REPEATABLE READ) finds
//    a = 5 at its place in version 0.
// 2. W deletes a = 5, and updates a = 6; compact: version 1 drops
//    both.
// 3. R's delete of a = 5 by its place fails with SM_ERR_CONFLICT.
// 4. R2 (READ COMMITTED), with the places of version 0: its delete of
//    a = 5 fails with SM_ERR_NOTFOUND, and of a = 6 with
//    SM_ERR_UPDATED.
TEST_CASE("a writer of a row a newer version dropped fails") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R.
  load_rows(db, c, 100);
  auto [p5, id5] = where(db, c, 5);
  auto [p6, id6] = where(db, c, 6);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(count_in(ss2, c) == 100);
  // 2. W; version 1.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::tbl_delete_at(t, p5, id5) == 0);
  row_t r6(6, "w");
  REQUIRE(sm3::tbl_update_at(t, p6, id6, r6.d, r6.null) == 0);
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(compact(ss3, c, rgv(p5)));
  // 3. R.
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  CHECK(sm3::tbl_delete_at(t, p5, id5) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  sm3::tbl_close(t);
  sm3::abort(ss2);
  // 4. R2, at READ COMMITTED.
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  CHECK(sm3::tbl_delete_at(t, p5, id5) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  CHECK(sm3::tbl_delete_at(t, p6, id6) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_UPDATED);
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss2) == 0);
  CHECK(scan_rows(db, c).size() == 99);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a writer older than an elimination of a row deleted before
// it, after its snapshot, fails with SM_ERR_CONFLICT.
// 1. Row groups of 100 rows; load 100. R (REPEATABLE READ) finds
//    a = 5 at its place.
// 2. W deletes a = 5; eliminate: a = 5 is not moved in.
// 3. R's delete of a = 5 by its place fails with SM_ERR_CONFLICT.
TEST_CASE("an older writer of a row deleted before an elimination fails") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R.
  load_rows(db, c, 100);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p5, id5] = where_in(ss2, c, 5);
  // 2. W; the elimination.
  delete_rows(db, c, 5, 6);
  REQUIRE(eliminate(ss3, c, rgv(p5)));
  REQUIRE(row_groups(db, c) == 0);
  CHECK(scan_rows(db, c).size() == 99);
  // 3. R.
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  CHECK(sm3::tbl_delete_at(t, p5, id5) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CONFLICT);
  sm3::tbl_close(t);
  sm3::abort(ss2);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify RG compaction of a version with no live row leaves no
// version, and a job on a version gone fails with SM_ERR_NOTFOUND,
// which the sealer passes over.
// 1. Row groups of 100 rows; load 100, and delete them all.
// 2. Compact: done, and no row group is left; a scan finds no row.
// 3. Compact the version again: SM_ERR_NOTFOUND.
TEST_CASE("RG compaction of a version with no live row leaves none") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, all deleted.
  load_rows(db, c, 100);
  rgv_t rv = rgv(where(db, c, 5).first);
  delete_rows(db, c, 0, 100);
  // 2. The compaction.
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  CHECK(compact(ss3, c, rv));
  CHECK(row_groups(db, c) == 0);
  CHECK(scan_rows(db, c).empty());
  // 3. Again.
  REQUIRE(sm3::begin(ss3, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss3, c, sm1::SM_LOCKMODE_IX, t) == 0);
  bool done = true;
  CHECK(sm3::tbl_compact_rg(t, rv.rg_id, rv.ver, done) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_NOTFOUND);
  CHECK_FALSE(done);
  sm3::tbl_close(t);
  sm3::abort(ss3);
  sm3::session_close(ss3);
}

// Verify a writer whose snapshot is older than an elimination and the
// seal that takes the rows again deletes the row in its new row group,
// and no longer sees it.
// 1. Row groups of 100 rows; load 100. R (REPEATABLE READ) finds
//    a = 5 at its place in version 0.
// 2. Eliminate version 0; seal the delta store: a new row group of
//    the 100 rows.
// 3. R deletes a = 5 by its old place: R counts 99, without a = 5.
// 4. R commits: 99 rows, in the new row group.
TEST_CASE("a writer older than an elimination and the seal after it") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R.
  load_rows(db, c, 100);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p5, id5] = where_in(ss2, c, 5);
  // 2. The elimination, and the seal.
  REQUIRE(eliminate(ss3, c, rgv(p5)));
  REQUIRE(seal(ss3, c));
  auto [q5, qid5] = where(db, c, 5);
  REQUIRE(q5.rg_id != 0);
  REQUIRE(q5.rg_id != p5.rg_id);
  // 3. R's delete.
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t, p5, id5) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  CHECK_FALSE(sees(ss2, c, 5));
  CHECK(count_in(ss2, c) == 99);
  // 4. Committed.
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == 99);
  CHECK(rows.count(5) == 0);
  CHECK(row_groups(db, c) == 1);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

namespace {

/* The _id of each row of c, by a, as a new transaction sees them. */
std::map<int32_t, uint64_t> ids_by_a(col_db_t &db, uint64_t c) {
  std::map<int32_t, uint64_t> out;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
    out[sm2::datum_to_int32(d[0])] = id;
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  return out;
}

} // namespace

// Verify a REPEATABLE READ writer open across the sealer's jobs, run
// by hand, sees its snapshot and its own writes, each row once, and
// that its writes land where the rows are: a random workload. W
// writes the even rows alone, and another transaction the odd ones,
// and neither deletes from a row group the other wrote since W began,
// so no write of W conflicts, and none waits.
// 1. Row groups of 100 rows; load 300 rows, and insert 150 more: three
//    row groups and the delta store.
// 2. In each of 12 rounds, W begins; then 40 random steps: W deletes,
//    updates or inserts an even row, by its place or by its _id;
//    another transaction does so to an odd row; or a job runs: a seal,
//    or an RG compaction or an elimination of a version.
//    A write of W in four is under a savepoint, rolled back half the
//    time. A round in three, W prepares, and jobs run while it is
//    prepared.
// 3. Every 8 steps, W's view is its snapshot and its own writes, each
//    row once; R's, a reader of the same age, is its snapshot.
// 4. W commits: a new transaction's view is the model.
// With SM3_SEALER set, the sealer runs its own jobs too, between the
// steps and during them; a job by hand that meets one of them gives
// up, or finds its version gone.
TEST_CASE("an old writer agrees across the sealer's jobs") {
  // SM3_TOAST, if set, turns TOAST on, and writes values out of line.
  const bool toast = std::getenv("SM3_TOAST") != nullptr;
  col_db_t db(100, toast);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  const bool sealer = std::getenv("SM3_SEALER") != nullptr;
  sm1::env_t *env = db.env();
  if (sealer) {
    REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
              sm1::session_t *s = nullptr;
              return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
            }) == 0);
  }
  // A job by hand: 0 a seal, 1 an RG compaction, 2 an elimination; with the
  // sealer, a version gone, or a row it holds, is no failure.
  auto run_job = [&](sm3::session_t *ss, unsigned job, rgv_t rv) {
    // The seal runs in a transaction of its own.
    if (job == 0) {
      bool done = false;
      if (sm3::tbl_seal(ss, c, done) != 0) {
        sm1::errnum_t e = sm1::errnum();
        REQUIRE_MESSAGE(sealer, "job 0: " << sm1::errmsg());
        REQUIRE_MESSAGE((e == sm1::SM_ERR_NOTFOUND || e == sm1::SM_ERR_SEALED),
                        "job 0: " << sm1::errmsg());
      }
      return;
    }
    REQUIRE(sm3::begin(ss, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    bool done = false;
    int rc = job == 1 ? sm3::tbl_compact_rg(t, rv.rg_id, rv.ver, done)
                      : sm3::tbl_eliminate_rg(t, rv.rg_id, rv.ver, done);
    sm1::errnum_t e = rc == 0 ? sm1::SM_OK : sm1::errnum();
    sm3::tbl_close(t);
    if (rc == 0) {
      REQUIRE_MESSAGE(sm3::commit(ss) == 0, sm1::errmsg());
      return;
    }
    REQUIRE_MESSAGE(sealer, "job " << job << ": " << sm1::errmsg());
    REQUIRE_MESSAGE((e == sm1::SM_ERR_NOTFOUND || e == sm1::SM_ERR_SEALED),
                    "job " << job << ": " << sm1::errmsg());
    sm3::abort(ss);
  };
  // 1. The rows.
  load_rows(db, c, 300);
  insert_rows(db, c, 300, 450);
  // Every row of c whole, as ss's open transaction sees it.
  auto view = [&](sm3::session_t *ss) {
    return toast ? whole_rows(ss, c) : rows_in(ss, c);
  };
  // Every row of c whole, as a new transaction sees it.
  auto now = [&]() {
    db.begin(sm1::xctlevel_t::repeatable_read);
    auto rows = view(db.ss);
    db.commit();
    return rows;
  };
  std::map<int32_t, std::string> model = now();
  std::map<int32_t, uint64_t> ids = ids_by_a(db, c);
  REQUIRE(model.size() == 450);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr, *ss4 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss4) == 0);
  // SM3_SEED, if set, picks another workload, to hunt with.
  const char *seed = std::getenv("SM3_SEED");
  std::mt19937 rng(seed ? std::strtoul(seed, nullptr, 10) : 20261122);
  int32_t next_a = 1000;
  // A random key of m whose a has parity odd, or INT32_MIN if none.
  auto pick = [&](const std::map<int32_t, std::string> &m, int odd) {
    std::vector<int32_t> keys;
    for (const auto &[a, b] : m) {
      if ((a & 1) == odd) {
        keys.push_back(a);
      }
    }
    return keys.empty() ? INT32_MIN : keys[rng() % keys.size()];
  };
  // The writes that reached a row group: W's, and the others'.
  int to_rg = 0, to_rg_odd = 0;
  // The row groups W, and the others since it began, deleted rows of.
  std::set<uint64_t> held, hot;
  // A write of row a in ss's open transaction: 0 delete, 1 update, 2
  // insert; by its place (as ss sees it) or by its _id. A row whose
  // row group the other side wrote is passed over; after 20, an insert.
  // False if the write met the other side's: with the sealer alone, which
  // can move the row to another row group after it is picked.
  auto write = [&](sm3::session_t *ss, std::map<int32_t, std::string> &m,
                   int odd, int step) {
    unsigned op = m.size() < 200 ? 2 : rng() % 3;
    int32_t a = INT32_MIN;
    std::pair<sm3::place_t, uint64_t> at;
    std::set<uint64_t> rgs;
    for (int tries = 0; op != 2; tries++) {
      a = pick(m, odd);
      REQUIRE(a != INT32_MIN);
      at = where_in(ss, c, a);
      rgs = reaches(ss3, c, at.first.rg_id, a);
      if (!overlap(rgs, odd ? held : hot)) {
        break;
      }
      op = tries < 20 ? op : 2;
    }
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    if (op == 2) {
      a = next_a++;
      a = (a & ~1) | odd;
      next_a = a + 2;
      row_t r(a, "i" + std::to_string(step));
      uint64_t id = 0;
      REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
      m[a] = "i" + std::to_string(step);
      ids[a] = id;
    } else {
      auto [p, id] = at;
      REQUIRE(id == ids[a]);
      if (!rgs.empty()) {
        (odd ? to_rg_odd : to_rg)++;
      }
      (odd ? hot : held).merge(rgs);
      bool by_place = rng() % 2;
      // With TOAST, an update in eight is out of line.
      std::string v = "u" + std::to_string(step);
      if (toast && rng() % 8 == 0) {
        v = std::string(2000, static_cast<char>('a' + step % 26)) + v;
      }
      row_t r(a, v);
      // W is on this thread too: a wait for it would not end.
      REQUIRE(sm1::set_qa_nowait(sm3::session_sm1(ss), odd) == 0);
      int rc = op == 0 ? (by_place ? sm3::tbl_delete_at(t, p, id)
                                   : sm3::tbl_delete(t, id))
                       : (by_place ? sm3::tbl_update_at(t, p, id, r.d, r.null)
                                   : sm3::tbl_update(t, id, r.d, r.null));
      if (rc != 0 && sealer &&
          sm1::errnum() == (odd ? sm1::SM_ERR_BLOCKED : sm1::SM_ERR_CONFLICT)) {
        sm3::tbl_close(t);
        REQUIRE(sm1::set_qa_nowait(sm3::session_sm1(ss), false) == 0);
        return false;
      }
      REQUIRE_MESSAGE(rc == 0, "step " << step << " op " << op << " a " << a
                                       << " place " << p.rg_id << "." << p.ver
                                       << "/" << p.rno << " by_place "
                                       << by_place << ": e " << sm1::errnum()
                                       << " " << std::string(sm1::errmsg()));
      REQUIRE(sm1::set_qa_nowait(sm3::session_sm1(ss), false) == 0);
      if (op == 0) {
        m.erase(a);
      } else {
        m[a] = v;
      }
    }
    sm3::tbl_close(t);
    return true;
  };
  for (int round = 0, step = 0; round < 12; round++) {
    // 2. W, and the steps.
    REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
    REQUIRE(sm3::begin(ss4, sm1::xctlevel_t::repeatable_read) == 0);
    held.clear();
    hot.clear();
    const std::map<int32_t, std::string> snapshot = model;
    std::map<int32_t, std::string> seen = model;
    bool lost = false; // W met a conflict: with the sealer alone
    for (int k = 0; k < 40 && !lost; k++, step++) {
      unsigned what = rng() % 3;
      if (what == 0) {
        // A write in four under a savepoint, rolled back half the time:
        // its deletes and its delta writes go with it.
        int depth = rng() % 4 == 0 ? sm3::savepoint(ss2) : -1;
        auto before = seen;
        auto ids_before = ids;
        if (!write(ss2, seen, 0, step)) {
          lost = true;
          break;
        }
        if (depth >= 0 && rng() % 2) {
          REQUIRE(sm3::rollback(ss2, depth) == 0);
          seen = before;
          ids = ids_before;
        } else if (depth >= 0) {
          REQUIRE(sm3::forget(ss2, depth) == 0);
        }
      } else if (what == 1) {
        db.begin();
        if (write(db.ss, model, 1, step)) {
          db.commit();
        } else {
          sm3::abort(db.ss);
        }
      } else {
        std::vector<rgv_t> rgs = rg_ids(db, c);
        unsigned job = rng() % 3;
        run_job(ss3, rgs.empty() ? 0 : job,
                rgs.empty() ? rgv_t{} : rgs[rng() % rgs.size()]);
      }
      // 3. W's view.
      if (k % 8 == 7) {
        auto in_w = view(ss2);
        REQUIRE_MESSAGE(in_w == seen, "round " << round << " step " << step);
        REQUIRE_MESSAGE(view(ss4) == snapshot,
                        "R: round " << round << " step " << step);
      }
    }
    // 4. W commits; a round in three, W prepares first, and jobs run
    //    while it is prepared, before COMMIT PREPARED.
    if (lost) {
      sm3::abort(ss2);
      REQUIRE(sm3::commit(ss4) == 0);
      REQUIRE_MESSAGE(now() == model, "after round " << round);
      continue;
    }
    if (rng() % 3 == 0) {
      std::string gid = "w" + std::to_string(round);
      REQUIRE_MESSAGE(sm3::prepare(ss2, gid) == 0, sm1::errmsg());
      for (int j = 0; j < 4; j++) {
        std::vector<rgv_t> rgs = rg_ids(db, c);
        run_job(ss3, rgs.empty() ? 0 : rng() % 3,
                rgs.empty() ? rgv_t{} : rgs[rng() % rgs.size()]);
      }
      REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, gid) == 0, sm1::errmsg());
    } else {
      REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
    }
    REQUIRE(sm3::commit(ss4) == 0);
    for (auto it = model.begin(); it != model.end();) {
      it = (it->first & 1) == 0 ? model.erase(it) : std::next(it);
    }
    for (const auto &[a, b] : seen) {
      if ((a & 1) == 0) {
        model[a] = b;
      }
    }
    REQUIRE_MESSAGE(now() == model, "after round " << round);
  }
  MESSAGE("writes that reached a row group: " << to_rg << ", " << to_rg_odd);
  CHECK(to_rg > 0);
  CHECK(to_rg_odd > 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
  sm3::session_close(ss4);
  if (sealer) {
    sm3::sealer_detach(db.cat);
  }
}

// Verify READ COMMITTED writers of the same rows, across the sealer's
// jobs run by hand, end as one after the other, as digres retries a
// write: a random workload.
// 1. Row groups of 100 rows; load 300 rows, and insert 150 more.
// 2. In each of 300 steps: W1 finds a random row's place; then W2
//    updates or deletes a random row, perhaps the same, and commits;
//    then a job runs, perhaps: a seal, an RG compaction or an
//    elimination.
// 3. W1 updates or deletes its row by its place: SM_ERR_UPDATED is
//    answered by a read of the newest version and a write by _id, as
//    digres does; SM_ERR_NOTFOUND means the row is gone. W1 commits.
// 4. Every 25 steps, a new transaction's view is the model.
TEST_CASE("READ COMMITTED writers agree across the sealer's jobs") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, 300);
  insert_rows(db, c, 300, 450);
  std::map<int32_t, std::string> model = scan_rows(db, c);
  std::map<int32_t, uint64_t> ids = ids_by_a(db, c);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  // SM3_SEALER, if set, runs the sealer's own jobs too.
  const bool sealer = std::getenv("SM3_SEALER") != nullptr;
  sm1::env_t *env = db.env();
  if (sealer) {
    REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
              sm1::session_t *s = nullptr;
              return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
            }) == 0);
  }
  const char *seed = std::getenv("SM3_SEED");
  std::mt19937 rng(seed ? std::strtoul(seed, nullptr, 10) : 20261123);
  auto any = [&]() {
    auto it = model.begin();
    std::advance(it, rng() % model.size());
    return it->first;
  };
  // A job by hand: 0 a seal, 1 an RG compaction, 2 an elimination.
  auto run_job = [&](unsigned job) {
    std::vector<rgv_t> rgs = rg_ids(db, c);
    if (rgs.empty()) {
      job = 0;
    }
    rgv_t rv = rgs.empty() ? rgv_t{} : rgs[rng() % rgs.size()];
    // The seal runs in a transaction of its own.
    if (job == 0) {
      bool done = false;
      if (sm3::tbl_seal(ss3, c, done) != 0) {
        sm1::errnum_t e = sm1::errnum();
        REQUIRE_MESSAGE(
            (sealer && (e == sm1::SM_ERR_NOTFOUND || e == sm1::SM_ERR_SEALED)),
            "job 0: " << sm1::errmsg());
      }
      return;
    }
    REQUIRE(sm3::begin(ss3, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss3, c, sm1::SM_LOCKMODE_IX, t) == 0);
    bool done = false;
    int rc = job == 1 ? sm3::tbl_compact_rg(t, rv.rg_id, rv.ver, done)
                      : sm3::tbl_eliminate_rg(t, rv.rg_id, rv.ver, done);
    sm1::errnum_t e = rc == 0 ? sm1::SM_OK : sm1::errnum();
    sm3::tbl_close(t);
    if (rc != 0) {
      // A version the sealer took, or a row it holds.
      REQUIRE_MESSAGE(
          (sealer && (e == sm1::SM_ERR_NOTFOUND || e == sm1::SM_ERR_SEALED)),
          "job " << job << ": " << sm1::errmsg());
      sm3::abort(ss3);
      return;
    }
    REQUIRE(sm3::commit(ss3) == 0);
  };
  for (int step = 0; step < 300 && model.size() > 50; step++) {
    // 2. W1's place; W2; a job.
    REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
    int32_t a1 = any();
    auto [p1, id1] = where_in(ss2, c, a1);
    REQUIRE(id1 == ids[a1]);
    int32_t a2 = rng() % 3 == 0 ? a1 : any();
    bool del2 = rng() % 4 == 0;
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    row_t r2(a2, "w2-" + std::to_string(step));
    REQUIRE_MESSAGE((del2 ? sm3::tbl_delete(t, ids[a2])
                          : sm3::tbl_update(t, ids[a2], r2.d, r2.null)) == 0,
                    sm1::errmsg());
    sm3::tbl_close(t);
    db.commit();
    if (del2) {
      model.erase(a2);
    } else {
      model[a2] = "w2-" + std::to_string(step);
    }
    int job = -1;
    if (rng() % 2) {
      job = static_cast<int>(rng() % 3);
      run_job(static_cast<unsigned>(job));
    }
    // 3. W1's write by its place, retried as digres retries it.
    int first = 0;
    sm1::errnum_t first_e = sm1::SM_OK;
    bool del1 = rng() % 4 == 0;
    row_t r1(a1, "w1-" + std::to_string(step));
    REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
    int rc = del1 ? sm3::tbl_delete_at(t, p1, id1)
                  : sm3::tbl_update_at(t, p1, id1, r1.d, r1.null);
    sm1::errnum_t e = rc == 0 ? sm1::SM_OK : sm1::errnum();
    first = rc;
    first_e = e;
    int latest = 2;
    if (rc != 0 && e == sm1::SM_ERR_UPDATED) {
      std::string_view tuple;
      int r = sm3::tbl_read_latest(t, id1, tuple);
      REQUIRE_MESSAGE(r >= 0, std::string(sm1::errmsg()));
      latest = r;
      if (r == 0) {
        rc = del1 ? sm3::tbl_delete(t, id1)
                  : sm3::tbl_update(t, id1, r1.d, r1.null);
        e = rc == 0 ? sm1::SM_OK : sm1::errnum();
      } else {
        e = sm1::SM_ERR_NOTFOUND;
      }
    }
    sm3::tbl_close(t);
    REQUIRE_MESSAGE((rc == 0 || e == sm1::SM_ERR_NOTFOUND),
                    "step " << step << " a " << a1 << " a2 " << a2 << " del1 "
                            << del1 << " del2 " << del2 << " job " << job
                            << " place " << p1.rg_id << "." << p1.ver << "/"
                            << p1.rno << " first " << first << "/" << first_e
                            << " latest " << latest << " e " << e << ": "
                            << std::string(sm1::errmsg()));
    REQUIRE(sm3::commit(ss2) == 0);
    if (rc == 0) {
      REQUIRE_MESSAGE(model.count(a1) == 1,
                      "step " << step << ": W1 wrote a row W2 deleted");
      if (del1) {
        model.erase(a1);
      } else {
        model[a1] = "w1-" + std::to_string(step);
      }
    } else {
      REQUIRE_MESSAGE(model.count(a1) == 0,
                      "step " << step << ": W1 found no row W2 kept: a1 " << a1
                              << " a2 " << a2 << " del1 " << del1 << " del2 "
                              << del2 << " job " << job << " place " << p1.rg_id
                              << "." << p1.ver << "/" << p1.rno << " first "
                              << first << "/" << first_e << " e " << e);
    }
    // 4. Agreement.
    if (step % 25 == 24) {
      REQUIRE_MESSAGE(scan_rows(db, c) == model, "step " << step);
    }
  }
  CHECK(scan_rows(db, c) == model);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
  if (sealer) {
    sm3::sealer_detach(db.cat);
  }
}

// Verify a read of the newest version of a row the seal took from the
// delta store reads it from its row group, as for a row a bulk load
// wrote there; the seal's tombstone at its delta key says no more
// than that the row is elsewhere.
// 1. Row groups of 100 rows; insert 100 rows one at a time, and seal
//    them.
// 2. At READ COMMITTED, lock a = 5, and read its newest version: the
//    row, from its row group.
// 3. Update a = 6 by its old place after W deletes it: SM_ERR_NOTFOUND,
//    not SM_ERR_SEALED.
TEST_CASE("a read of the newest version of a sealed row finds it") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, sealed.
  insert_rows(db, c, 0, 100);
  auto [p6, id6] = where(db, c, 6);
  REQUIRE(p6.rg_id == 0);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(seal(ss3, c));
  auto [q6, qid6] = where(db, c, 6);
  REQUIRE(q6.rg_id != 0);
  uint64_t id5 = where(db, c, 5).second;
  // 2. The newest version of a = 5.
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::tbl_lock(t, id5, sm1::SM_LOCKMODE_EX) == 0);
  std::string_view tuple;
  CHECK_MESSAGE(sm3::tbl_read_latest(t, id5, tuple) == 0,
                std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss2) == 0);
  // 3. a = 6, deleted by W, written at its place.
  delete_rows(db, c, 6, 7);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r6(6, "x");
  CHECK(sm3::tbl_update_at(t, q6, qid6, r6.d, r6.null) == -1);
  CHECK_MESSAGE(sm1::errnum() == sm1::SM_ERR_NOTFOUND,
                std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss2) == 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a READ COMMITTED writer of a row updated since is told
// SM_ERR_UPDATED, so it reads the row's new version and writes it; a
// row deleted since is SM_ERR_NOTFOUND.
// 1. Row groups of 100 rows; load 100. W1 (READ COMMITTED) finds
//    a = 5 and a = 6 at their places.
// 2. W2 updates a = 5 and deletes a = 6.
// 3. W1's update of a = 5 by its place: SM_ERR_UPDATED; by its _id, it
//    goes. W1's delete of a = 6 by its place: SM_ERR_NOTFOUND.
TEST_CASE("a write of a row updated since is told it was updated") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; W1's places.
  load_rows(db, c, 100);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  auto [p5, id5] = where_in(ss2, c, 5);
  auto [p6, id6] = where_in(ss2, c, 6);
  // 2. W2.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t w(5, "w2");
  REQUIRE(sm3::tbl_update_at(t, p5, id5, w.d, w.null) == 0);
  REQUIRE(sm3::tbl_delete_at(t, p6, id6) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 3. W1.
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r(5, "w1");
  CHECK(sm3::tbl_update_at(t, p5, id5, r.d, r.null) == -1);
  CHECK_MESSAGE(sm1::errnum() == sm1::SM_ERR_UPDATED,
                std::string(sm1::errmsg()));
  std::string_view tuple;
  REQUIRE(sm3::tbl_read_latest(t, id5, tuple) == 0);
  REQUIRE_MESSAGE(sm3::tbl_update(t, id5, r.d, r.null) == 0,
                  std::string(sm1::errmsg()));
  CHECK(sm3::tbl_delete_at(t, p6, id6) == -1);
  CHECK_MESSAGE(sm1::errnum() == sm1::SM_ERR_NOTFOUND,
                std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss2) == 0);
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == 99);
  CHECK(rows[5] == "w1");
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify first-committer-wins judges a REPEATABLE READ writer across
// the sealer's jobs run by hand: its write of a row fails with
// SM_ERR_CONFLICT when another transaction changed the row after its
// snapshot, whatever moved the row meanwhile, and else only when one
// deleted from the row's row group since. A random workload.
// 1. Row groups of 100 rows; load 300 rows, and insert 150 more.
// 2. In each of 30 rounds, W begins; then up to 25 random steps:
//    another transaction updates or deletes a row, of no row group W
//    wrote, which W's later writes of it must conflict with; or a job
//    runs; or W updates or
//    deletes a row it sees, by its place or by its _id.
// 3. A conflict ends W's round, aborted: it must be on a row changed
//    since, or of a row group deleted from since. A write that goes
//    must be on a row not changed since.
// 4. At the round's end W commits, and a new transaction's view is
//    the model, and ANALYZE's count of live rows its size.
TEST_CASE("first-committer-wins agrees across the sealer's jobs") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, 300);
  insert_rows(db, c, 300, 450);
  std::map<int32_t, std::string> model = scan_rows(db, c);
  std::map<int32_t, uint64_t> ids = ids_by_a(db, c);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  const char *seed = std::getenv("SM3_SEED");
  std::mt19937 rng(seed ? std::strtoul(seed, nullptr, 10) : 20261124);
  auto any = [&](const std::map<int32_t, std::string> &m) {
    auto it = m.begin();
    std::advance(it, rng() % m.size());
    return it->first;
  };
  auto run_job = [&](unsigned job) {
    std::vector<rgv_t> rgs = rg_ids(db, c);
    if (rgs.empty()) {
      job = 0;
    }
    rgv_t rv = rgs.empty() ? rgv_t{} : rgs[rng() % rgs.size()];
    // The seal runs in a transaction of its own.
    if (job == 0) {
      bool done = false;
      REQUIRE_MESSAGE(sm3::tbl_seal(ss3, c, done) == 0,
                      "job 0: " << sm1::errmsg());
      return;
    }
    REQUIRE(sm3::begin(ss3, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss3, c, sm1::SM_LOCKMODE_IX, t) == 0);
    bool done = false;
    int rc = job == 1 ? sm3::tbl_compact_rg(t, rv.rg_id, rv.ver, done)
                      : sm3::tbl_eliminate_rg(t, rv.rg_id, rv.ver, done);
    REQUIRE_MESSAGE(rc == 0, "job " << job << ": " << sm1::errmsg());
    sm3::tbl_close(t);
    REQUIRE(sm3::commit(ss3) == 0);
  };
  int conflicts = 0, rg_conflicts = 0, goes = 0;
  for (int round = 0, step = 0; round < 30 && model.size() > 100; round++) {
    // 2. W, and the steps.
    REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
    std::map<int32_t, std::string> seen = model, mine;
    std::set<int32_t> changed, gone_mine;
    std::set<uint64_t> held, hot; // the row groups W, the others wrote
    bool aborted = false;
    for (int k = 0; k < 25 && !aborted; k++, step++) {
      unsigned what = rng() % 3;
      if (what == 0) {
        // Another transaction, on a row W has not written.
        int32_t a = any(model);
        std::set<uint64_t> rgs = reaches(ss3, c, 0, a);
        if (mine.count(a) || gone_mine.count(a) || overlap(rgs, held)) {
          continue;
        }
        hot.merge(rgs);
        bool del = rng() % 4 == 0;
        db.begin();
        sm3::table_t *t = nullptr;
        REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
        row_t r(a, "o" + std::to_string(step));
        REQUIRE_MESSAGE((del ? sm3::tbl_delete(t, ids[a])
                             : sm3::tbl_update(t, ids[a], r.d, r.null)) == 0,
                        sm1::errmsg());
        sm3::tbl_close(t);
        db.commit();
        if (del) {
          model.erase(a);
        } else {
          model[a] = "o" + std::to_string(step);
        }
        changed.insert(a);
      } else if (what == 1) {
        run_job(rng() % 3);
      } else {
        // W, on a row it sees and has not deleted: one changed since,
        // a third of the time.
        int32_t a = any(seen);
        if (!changed.empty() && rng() % 3 == 0) {
          auto it = changed.begin();
          std::advance(it, rng() % changed.size());
          a = *it;
        }
        auto [p, id] = where_in(ss2, c, a);
        REQUIRE(id == ids[a]);
        bool del = rng() % 4 == 0, by_place = rng() % 2;
        std::set<uint64_t> rgs = reaches(ss3, c, p.rg_id, a);
        const bool rg_changed = overlap(rgs, hot);
        held.merge(rgs);
        sm3::table_t *t = nullptr;
        REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
        row_t r(a, "w" + std::to_string(step));
        int rc = del ? (by_place ? sm3::tbl_delete_at(t, p, id)
                                 : sm3::tbl_delete(t, id))
                     : (by_place ? sm3::tbl_update_at(t, p, id, r.d, r.null)
                                 : sm3::tbl_update(t, id, r.d, r.null));
        sm1::errnum_t e = rc == 0 ? sm1::SM_OK : sm1::errnum();
        std::string msg = rc == 0 ? "" : std::string(sm1::errmsg());
        sm3::tbl_close(t);
        // 3. A conflict on each row changed since; and on a row group
        //    changed since, but for a delete from a version W skips.
        if (changed.count(a) || (rg_changed && rc != 0)) {
          REQUIRE_MESSAGE(e == sm1::SM_ERR_CONFLICT,
                          "step " << step << " a " << a << " del " << del
                                  << " by_place " << by_place << " place "
                                  << p.rg_id << "." << p.ver << "/" << p.rno
                                  << ": " << msg);
          sm3::abort(ss2);
          aborted = true;
          (changed.count(a) ? conflicts : rg_conflicts)++;
        } else {
          REQUIRE_MESSAGE(rc == 0, "step " << step << " a " << a << " del "
                                           << del << " by_place " << by_place
                                           << " place " << p.rg_id << "."
                                           << p.ver << "/" << p.rno << ": "
                                           << msg);
          goes++;
          if (del) {
            seen.erase(a);
            mine.erase(a);
            gone_mine.insert(a);
          } else {
            seen[a] = "w" + std::to_string(step);
            mine[a] = seen[a];
          }
        }
      }
    }
    // 4. W commits; the model takes its writes.
    if (!aborted) {
      REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
      for (const auto &[a, b] : mine) {
        model[a] = b;
      }
      for (int32_t a : gone_mine) {
        model.erase(a);
      }
    }
    REQUIRE_MESSAGE(scan_rows(db, c) == model, "after round " << round);
    // ANALYZE's count of live rows is exact: the versions' rows less
    // their dead ones, and the delta store's.
    db.begin(sm1::xctlevel_t::repeatable_read);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    std::mt19937_64 srng(round);
    sm3::sample_t smp;
    REQUIRE_MESSAGE(sm3::sample_table(t, 1, srng, smp) == 0, sm1::errmsg());
    CHECK_MESSAGE(smp.live_rows == model.size(), "after round " << round);
    sm3::tbl_close(t);
    db.commit();
  }
  CHECK(conflicts > 0);
  CHECK(rg_conflicts > 0);
  CHECK(goes > 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a REPEATABLE READ writer by _id alone of a row another
// transaction deleted since its snapshot fails with SM_ERR_CONFLICT,
// not SM_ERR_NOTFOUND, whether the row was in a row group at the
// snapshot or in the delta store, sealed since.
// 1. Row groups of 100 rows; load 100, and insert 100 more one at a
//    time. R (REPEATABLE READ) sees all 200.
// 2. Seal the delta store; W deletes a = 5, of the load, and
//    a = 105, sealed since R began.
// 3. R's delete of a = 5 by its _id: SM_ERR_CONFLICT. R2 (REPEATABLE
//    READ, as old): its delete of a = 105 by its _id, too.
TEST_CASE("an RR writer by _id of a row deleted since conflicts") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R and R2.
  load_rows(db, c, 100);
  insert_rows(db, c, 100, 200);
  uint64_t id5 = where(db, c, 5).second;
  uint64_t id105 = where(db, c, 105).second;
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr, *ss4 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss4) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(sm3::begin(ss4, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(count_in(ss2, c) == 200);
  CHECK(count_in(ss4, c) == 200);
  // 2. The seal; W.
  REQUIRE(seal(ss3, c));
  delete_rows(db, c, 5, 6);
  delete_rows(db, c, 105, 106);
  // 3. R and R2.
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  CHECK(sm3::tbl_delete(t, id5) == -1);
  CHECK_MESSAGE(sm1::errnum() == sm1::SM_ERR_CONFLICT,
                std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  sm3::abort(ss2);
  REQUIRE(sm3::tbl_open(ss4, c, sm1::SM_LOCKMODE_IX, t) == 0);
  CHECK(sm3::tbl_delete(t, id105) == -1);
  CHECK_MESSAGE(sm1::errnum() == sm1::SM_ERR_CONFLICT,
                std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  sm3::abort(ss4);
  CHECK(scan_rows(db, c).size() == 198);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
  sm3::session_close(ss4);
}

// Verify the by-value datums of 1, 2 and 4 bytes of a column store
// table's row groups read back as they were written, negative ones
// too: in a scan, after RG compaction, and after elimination, whose
// rows go into the delta store from the row group's bytes.
// 1. A table of (a int4, b int2, c bool, d float4); row groups of 100
//    rows; load 100 rows, b = -3a, c = a odd, d = -a / 4.
// 2. A scan gives each row's values.
// 3. Delete a = 0 .. 19, and compact: the same.
// 4. Eliminate: the same, from the delta store.
TEST_CASE("a row group's small by-value datums read back as written") {
  col_db_t db(100);
  db.begin();
  std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"b", sm2::type_int2.code, -1, false},
      {"c", sm2::type_bool.code, -1, false},
      {"d", sm2::type_float4.code, -1, false}};
  uint64_t c = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "s", cols, c,
                            {.column_store = true}) == 0);
  db.commit();
  // 1. The load.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int32_t a = 0; a < 100; a++) {
    sm2::datum_t d[4] = {sm2::datum_from_int32(a),
                         sm2::datum_from_int16(static_cast<int16_t>(-3 * a)),
                         sm2::datum_from_bool(a % 2 == 1),
                         sm2::datum_from_float(-a / 4.0f)};
    bool null[4] = {false, false, false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // Each row's values, as a new transaction scans them.
  auto check = [&](size_t n, const char *when) {
    db.begin(sm1::xctlevel_t::repeatable_read);
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    sm3::scan_t *scan = nullptr;
    REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
    uint64_t id;
    std::string_view tuple;
    size_t rows = 0;
    while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
      sm2::datum_t d[4];
      bool null[4];
      REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
      int32_t a = sm2::datum_to_int32(d[0]);
      CHECK_MESSAGE(sm2::datum_to_int16(d[1]) == -3 * a, when << " a " << a);
      CHECK_MESSAGE(sm2::datum_to_bool(d[2]) == (a % 2 == 1), when);
      CHECK_MESSAGE(sm2::datum_to_float(d[3]) == -a / 4.0f, when);
      CHECK_MESSAGE(a >= static_cast<int32_t>(100 - n), when << " a " << a);
      rows++;
    }
    sm3::tbl_scanend(scan);
    sm3::tbl_close(t);
    db.commit();
    CHECK_MESSAGE(rows == n, when);
  };
  // 2. A scan.
  check(100, "the load");
  // 3. RG compaction, after the deletes of a = 0 .. 19 by their
  //    places.
  std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 1);
  rgv_t rv = rgs[0];
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  {
    std::vector<std::pair<sm3::place_t, uint64_t>> gone;
    sm3::scan_t *scan = nullptr;
    REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
    uint64_t id;
    std::string_view tuple;
    while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
      sm2::datum_t d[4];
      bool null[4];
      REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
      if (sm2::datum_to_int32(d[0]) < 20) {
        gone.emplace_back(sm3::tbl_scan_place(scan), id);
      }
    }
    sm3::tbl_scanend(scan);
    REQUIRE(gone.size() == 20);
    for (auto [p, id] : gone) {
      REQUIRE(sm3::tbl_delete_at(t, p, id) == 0);
    }
  }
  sm3::tbl_close(t);
  db.commit();
  sm3::session_t *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(compact(ss3, c, rv));
  check(80, "RG compaction");
  // 4. Elimination.
  REQUIRE(eliminate(ss3, c, rv + 1));
  REQUIRE(row_groups(db, c) == 0);
  check(80, "elimination");
  sm3::session_close(ss3);
}

// Verify a writer older than an elimination deletes and updates a row
// whose value is out of line: the TOAST chunks elimination wrote for
// the moved-in row are moved-in too, so erasing them is no conflict.
// 1. Row groups of 100 rows, TOAST on; insert 100 rows, a = 5 and
//    a = 6 with b of 2,000 bytes, and seal them.
// 2. R (REPEATABLE READ) finds a = 5 and a = 6; eliminate: the rows
//    and their chunks are in the delta store.
// 3. R deletes a = 5 by its place, and updates a = 6 by its _id: no
//    conflict; R counts 99 rows.
// 4. R commits: 99 rows, a = 6 updated.
TEST_CASE("an older writer of an eliminated row out of line") {
  col_db_t db(100, true);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, sealed.
  const std::string big(2000, 'q');
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int32_t a = 0; a < 100; a++) {
    row_t r(a, a == 5 || a == 6 ? big : "s");
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  db.commit();
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(seal(ss3, c));
  // 2. R; the elimination.
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p5, id5] = where_in(ss2, c, 5);
  auto [p6, id6] = where_in(ss2, c, 6);
  REQUIRE(p5.rg_id != 0);
  REQUIRE(eliminate(ss3, c, rgv(p5)));
  // 3. R's writes.
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t, p5, id5) == 0,
                  std::string(sm1::errmsg()));
  row_t r6(6, "r");
  REQUIRE_MESSAGE(sm3::tbl_update(t, id6, r6.d, r6.null) == 0,
                  std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  CHECK(count_in(ss2, c) == 99);
  // 4. Committed.
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, std::string(sm1::errmsg()));
  db.begin(sm1::xctlevel_t::repeatable_read);
  auto rows = whole_rows(db.ss, c);
  db.commit();
  CHECK(rows.size() == 99);
  CHECK(rows.count(5) == 0);
  CHECK(rows[6] == "r");
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a READ COMMITTED write by _id alone of a row of a row group
// that another transaction deleted after the writer's view began
// fails with SM_ERR_NOTFOUND: the row is gone from the newest state,
// with nothing to read again.
// 1. Row groups of 100 rows; load 100 rows: one row group.
// 2. W1 (READ COMMITTED) finds a = 5; W2 deletes it, and commits.
// 3. W1's update of a = 5 by its _id: SM_ERR_NOTFOUND; W1 commits.
TEST_CASE("a READ COMMITTED write by _id of a row deleted since") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, 100);
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  // 2. W1's view; W2.
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  auto [p5, id5] = where_in(ss2, c, 5);
  REQUIRE(p5.rg_id != 0);
  delete_rows(db, c, 5, 6);
  // 3. W1's update.
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r(5, "w1");
  CHECK(sm3::tbl_update(t, id5, r.d, r.null) == -1);
  CHECK_MESSAGE(sm1::errnum() == sm1::SM_ERR_NOTFOUND,
                std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss2) == 0);
  CHECK(scan_rows(db, c).size() == 99);
  sm3::session_close(ss2);
}

// Verify a write by _id alone of a row that an elimination moves back
// into the delta store while the write looks for it writes the row
// there, at READ COMMITTED and at REPEATABLE READ, and is not lost.
// 1. Row groups of 100 rows; insert 100 rows one at a time, and seal
//    them: their delta keys hold the seal's tombstones.
// 2. W1 (READ COMMITTED) updates a = 5 by its _id; between its write
//    in the delta store and its lookup in the row groups, the row
//    group is eliminated (col_write_hook). The update goes.
// 3. Seal again; R (REPEATABLE READ) deletes a = 6 by its _id, with
//    the row group eliminated at the same moment. The delete goes,
//    and R no longer sees a = 6.
// 4. 99 rows; a = 5 updated.
TEST_CASE("a write by _id of a row an elimination moves back meanwhile") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, sealed.
  insert_rows(db, c, 0, 100);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(seal(ss3, c));
  uint64_t id5 = where(db, c, 5).second;
  uint64_t id6 = where(db, c, 6).second;
  // The hook eliminates the one row group, once.
  bool fired = false;
  auto eliminate_once = [&]() {
    fired = false;
    sm3::col_write_hook = [&]() {
      if (fired) {
        return;
      }
      fired = true;
      std::vector<rgv_t> rgs = rg_ids(db, c);
      REQUIRE(rgs.size() == 1);
      REQUIRE(eliminate(ss3, c, rgs[0]));
    };
  };
  // 2. W1, at READ COMMITTED.
  eliminate_once();
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  row_t r5(5, "w1");
  CHECK_MESSAGE(sm3::tbl_update(t, id5, r5.d, r5.null) == 0,
                std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss2) == 0);
  CHECK(fired);
  CHECK(row_groups(db, c) == 0);
  // 3. Sealed again; R, at REPEATABLE READ.
  REQUIRE(seal(ss3, c));
  eliminate_once();
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(count_in(ss2, c) == 100);
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  CHECK_MESSAGE(sm3::tbl_delete(t, id6) == 0, std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  CHECK(fired);
  CHECK_FALSE(sees(ss2, c, 6));
  CHECK(count_in(ss2, c) == 99);
  REQUIRE(sm3::commit(ss2) == 0);
  // 4. The rows.
  sm3::col_write_hook = nullptr;
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == 99);
  CHECK(rows[5] == "w1");
  CHECK(rows.count(6) == 0);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

// Verify a write by _id of a writer older than a compaction holds the row
// it found in a row group: an elimination tried then gives up, and the
// write goes once (ISSUE.md 1.7). Without the locks, the elimination moves
// the row, and a pinned delete finds no row (SM_ERR_NOTFOUND).
// 1. Load R rows, and delete a = 0 .. cut1 - 1. R (REPEATABLE READ)
//    sees version 0; compact into version 1.
// 2. In a statement, R writes a = R/2 by its _id; past its lookup, an
//    elimination of version 1 is tried (col_found_hook), and gives up.
//    Either an update, or a delete that pins the row it deletes: the
//    write goes, and the delete gives the row as it was.
// 3. R counts the rows it did, a = R/2 once if updated.
// 4. Commit: the rows, a = R/2 updated or gone; version 1 stays.
static void write_past_elimination(bool update) {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. R; version 1.
  const int a5 = rg_n / 2;
  load_rows(db, c, rg_n);
  delete_rows(db, c, 0, cut1);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  auto [p5, id5] = where_in(ss2, c, a5);
  REQUIRE(p5.ver == 0);
  REQUIRE(compact(ss3, c, rgv(p5)));
  // The hook tries to eliminate the newest version, once.
  bool fired = false;
  sm3::col_found_hook = [&]() {
    if (fired) {
      return;
    }
    fired = true;
    std::vector<rgv_t> rgs = rg_ids(db, c);
    REQUIRE(rgs.size() == 1);
    CHECK_FALSE(eliminate(ss3, c, rgs[0]));
  };
  // 2. R's write by _id.
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::stmt_begin(ss2) == 0);
  const bool updated = update;
  if (update) {
    row_t r5(a5, "r");
    CHECK_MESSAGE(sm3::tbl_update(t, id5, r5.d, r5.null) == 0,
                  std::string(sm1::errmsg()));
  } else {
    sm3::pin_ref_t ref{};
    std::string_view old;
    CHECK_MESSAGE(sm3::tbl_delete(t, id5, ref, old) == 0,
                  std::string(sm1::errmsg()));
    REQUIRE(sm3::pin_tuple(ref, old) == 0);
    CHECK(decode(t, old).first == a5);
    sm3::unpin(ref);
  }
  CHECK(fired);
  sm3::tbl_close(t);
  // 3. R's count.
  REQUIRE(sm3::stmt_begin(ss2) == 0);
  CHECK(count_in(ss2, c) == size_t(rg_n - cut1 - (updated ? 0 : 1)));
  CHECK(sees(ss2, c, a5) == updated);
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, std::string(sm1::errmsg()));
  // 4. The rows.
  sm3::col_found_hook = nullptr;
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == size_t(rg_n - cut1 - (updated ? 0 : 1)));
  CHECK(rows.count(a5) == (updated ? 1u : 0u));
  if (updated) {
    CHECK(rows[a5] == "r");
  }
  CHECK(row_groups(db, c) == 1);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

TEST_CASE("an update by _id holds its row past its lookup") {
  write_past_elimination(true);
}

TEST_CASE("a pinned delete by _id holds its row past its lookup") {
  write_past_elimination(false);
}

// Verify a delete by _id of a writer older than the seal holds the row it
// found in a row group: an elimination tried then gives up, and the delete
// goes once (ISSUE.md 1.7).
// 1. Row groups of 100 rows; insert 100 rows one at a time. R
//    (REPEATABLE READ) sees them in the delta store; seal them.
// 2. In a statement, R deletes a = 6 by its _id; past its lookup, an
//    elimination of the row group is tried (col_found_hook), and gives
//    up. The delete goes, and R no longer sees a = 6.
// 3. Commit: 99 rows; the row group stays.
TEST_CASE("a delete by _id older than the seal holds its row") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows; R; the seal.
  insert_rows(db, c, 0, 100);
  sm3::session_t *ss2 = nullptr, *ss3 = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
  REQUIRE(sm3::session_open(db.cat, db.open(), ss3) == 0);
  uint64_t id6 = where(db, c, 6).second;
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::repeatable_read) == 0);
  CHECK(count_in(ss2, c) == 100);
  REQUIRE(seal(ss3, c));
  bool fired = false;
  sm3::col_found_hook = [&]() {
    if (fired) {
      return;
    }
    fired = true;
    std::vector<rgv_t> rgs = rg_ids(db, c);
    REQUIRE(rgs.size() == 1);
    CHECK_FALSE(eliminate(ss3, c, rgs[0]));
  };
  // 2. R's delete by _id, in a statement.
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::stmt_begin(ss2) == 0);
  CHECK_MESSAGE(sm3::tbl_delete(t, id6) == 0, std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  CHECK(fired);
  REQUIRE(sm3::stmt_begin(ss2) == 0);
  CHECK_FALSE(sees(ss2, c, 6));
  CHECK(count_in(ss2, c) == 99);
  REQUIRE_MESSAGE(sm3::commit(ss2) == 0, std::string(sm1::errmsg()));
  // 3. The rows.
  sm3::col_found_hook = nullptr;
  CHECK(scan_rows(db, c).size() == 99);
  CHECK(row_groups(db, c) == 1);
  sm3::session_close(ss2);
  sm3::session_close(ss3);
}

namespace {

/*
 * The bytes a row (i, b of width bytes) takes in a row group: its
 * _id's 8, a's 4, and b's varlena, with its 4-byte header.
 */
uint64_t wide_bytes(size_t width) { return 8 + 4 + 4 + width; }

/* Insert rows a = from .. to - 1, b of width bytes, one at a time. */
void insert_wide(col_db_t &db, uint64_t c, int from, int to, size_t width) {
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int i = from; i < to; i++) {
    row_t r(i, std::string(width, 'a' + i % 26));
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_insert(t, r.d, r.null, id) == 0, sm1::errmsg());
  }
  sm3::tbl_close(t);
  db.commit();
}

/* Attach a sealer to db's catalog. */
void attach_sealer(col_db_t &db) {
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [env]() -> sm1::session_t * {
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
}

} // namespace

// Verify the bytes of a full row group are set for tests in range
// only (../COLSTORE.md §7).
// 1. 0 bytes and 128 MB + 1 fail with SM_ERR_INVALID.
// 2. 1 byte and 128 MB are taken.
TEST_CASE("the bytes of a full row group are set in range") {
  col_db_t db;
  // 1. Out of range.
  CHECK(sm3::cat_set_rg_bytes(db.cat, 0) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm3::cat_set_rg_bytes(db.cat, sm3::rg_max_bytes + 1) == -1);
  // 2. In range.
  CHECK(sm3::cat_set_rg_bytes(db.cat, 1) == 0);
  CHECK(sm3::cat_set_rg_bytes(db.cat, sm3::rg_max_bytes) == 0);
}

// Verify the seal makes a row group full at its bytes, before its
// rows, and no partial one (../COLSTORE.md §7, §10.1).
// 1. Row groups full at 100 rows' bytes; insert 99 rows of 1,000
//    bytes: the seal finds too few bytes, and seals nothing.
// 2. Insert 51 more: the seal makes one row group of 100 rows; 50
//    stay in the delta store.
// 3. Seal again: 50 rows are too few; every row is read once.
TEST_CASE("the seal makes a row group full at its bytes") {
  col_db_t db;
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 100 * wide_bytes(1000)) == 0);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. Too few bytes.
  insert_wide(db, c, 0, 99, 1000);
  CHECK_FALSE(seal(db.ss, c));
  CHECK(row_groups(db, c) == 0);
  // 2. A full row group by its bytes.
  insert_wide(db, c, 99, 150, 1000);
  CHECK(seal(db.ss, c));
  CHECK(row_groups(db, c) == 1);
  CHECK(rg_rows(db, c) == 100);
  CHECK(where(db, c, 99).first.rg_id != 0);
  CHECK(where(db, c, 100).first.rg_id == 0);
  // 3. Too few again; every row once.
  CHECK_FALSE(seal(db.ss, c));
  auto rows = scan_rows(db, c);
  REQUIRE(rows.size() == 150);
  CHECK(rows[149] == std::string(1000, 'a' + 149 % 26));
}

// Verify that row groups full by their bytes store their share of the
// rows for ANALYZE, and no more, over many of them (ISSUE.md 1.14).
// 1. A full row group is of 100 rows, and stores 30. Make 100 row groups
//    that are full at 11 rows' bytes: the share of each is 3.3 rows.
// 2. Each stores 3 rows or 4, and all of them 330, give or take 20: the
//    share rounded up is 400.
// 3. Make row groups of one row: each stores it.
TEST_CASE("a small row group stores its share of ANALYZE's rows") {
  col_db_t db(100);
  // 1.
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 11 * wide_bytes(200)) == 0);
  db.begin();
  uint64_t c = make(db, "c", true);
  uint64_t one = make(db, "one", true);
  db.commit();
  insert_wide(db, c, 0, 1100, 200);
  while (seal(db.ss, c)) {
  }
  // The rows that each row group of a table stores.
  auto stored = [&](uint64_t oid) {
    std::vector<size_t> out;
    db.begin();
    for (rgv_t rv : rgs_in(db.ss, oid)) {
      sm3::rg_stats_t stats;
      REQUIRE(stats_in(db.ss, oid, rv, stats));
      out.push_back(stats.rows.size());
    }
    db.commit();
    return out;
  };
  // 2.
  std::vector<size_t> n = stored(c);
  REQUIRE(n.size() == 100);
  size_t all = 0;
  for (size_t k : n) {
    CHECK((k == 3 || k == 4));
    all += k;
  }
  CHECK(all >= 310);
  CHECK(all <= 350);
  // 3.
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 1) == 0);
  insert_wide(db, one, 0, 5, 100);
  while (seal(db.ss, one)) {
  }
  CHECK(stored(one) == std::vector<size_t>(5, 1));
}

// Verify the seal counts a value out of line in TOAST at its own
// length, not its pointer's (../COLSTORE.md §7).
// 1. With TOAST on, row groups full at 100 rows' bytes; insert 100
//    rows of 2,000 bytes, each moved out of line.
// 2. The seal makes one row group of 100 rows, each b whole.
TEST_CASE("the seal counts a value in TOAST at its length") {
  col_db_t db(0, true);
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 100 * wide_bytes(2000)) == 0);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, out of line.
  insert_wide(db, c, 0, 100, 2000);
  db.begin();
  CHECK(toast_chunks(db.ss, db.s, c) >= 100);
  db.commit();
  // 2. One row group.
  CHECK(seal(db.ss, c));
  CHECK(rg_rows(db, c) == 100);
  db.begin(sm1::xctlevel_t::repeatable_read);
  auto rows = whole_rows(db.ss, c);
  db.commit();
  REQUIRE(rows.size() == 100);
  CHECK(rows[42] == std::string(2000, 'a' + 42 % 26));
}

// Verify a commit queues the seal at a row group's bytes, and a bulk
// load writes row groups full at their bytes (../COLSTORE.md §10.4).
// 1. Row groups full at 100 rows' bytes; attach a sealer; commit 99
//    rows of 1,000 bytes: no row group.
// 2. Commit one more: the table is queued and sealed, 100 rows.
// 3. Bulk load 250 rows of 1,000 bytes into d: two row groups of 100
//    rows, and 50 rows in the delta store.
TEST_CASE("a commit seals at a row group's bytes; a load writes them") {
  col_db_t db;
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 100 * wide_bytes(1000)) == 0);
  db.begin();
  uint64_t c = make(db, "c", true);
  uint64_t d = make(db, "d", true);
  db.commit();
  // 1. Not yet.
  attach_sealer(db);
  insert_wide(db, c, 0, 99, 1000);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  // 2. Now.
  insert_wide(db, c, 99, 100, 1000);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  CHECK(rg_rows(db, c) == 100);
  sm3::sealer_detach(db.cat);
  // 3. The load.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, d, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE_MESSAGE(sm3::tbl_load_open(t, l) == 0, sm1::errmsg());
  for (int i = 0; i < 250; i++) {
    row_t r(i, std::string(1000, 'x'));
    uint64_t id = 0;
    REQUIRE_MESSAGE(sm3::tbl_load_add(l, r.d, r.null, id) == 0, sm1::errmsg());
  }
  REQUIRE_MESSAGE(sm3::tbl_load_close(l) == 0, std::string(sm1::errmsg()));
  sm3::tbl_close(t);
  db.commit();
  CHECK(row_groups(db, d) == 2);
  CHECK(rg_rows(db, d) == 200);
  CHECK(scan_rows(db, d).size() == 250);
}

// Verify an insert that takes the arbiter path queues the seal as a
// plain insert does, with no scan (../COLSTORE.md §10.4; dg issue 45).
// 1. Row groups full at 100 rows' bytes; attach a sealer; commit 99
//    rows of 1,000 bytes by tbl_insert_arbiter: no row group.
// 2. Commit one more the same way: the table is queued and sealed,
//    100 rows, and no scan has run.
TEST_CASE("an arbiter insert queues the seal at a row group's bytes") {
  col_db_t db;
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 100 * wide_bytes(1000)) == 0);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  attach_sealer(db);
  auto arbiter_insert = [&](int from, int to) {
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    for (int i = from; i < to; i++) {
      row_t r(i, std::string(1000, 'a' + i % 26));
      uint64_t id = 0;
      REQUIRE_MESSAGE(0 == sm3::tbl_insert_arbiter(t, r.d, r.null, {}, id),
                      sm1::errmsg());
    }
    sm3::tbl_close(t);
    db.commit();
  };
  // 1. Not yet.
  arbiter_insert(0, 99);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  // 2. Now, with no scan between.
  arbiter_insert(99, 100);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  CHECK(rg_rows(db, c) == 100);
  sm3::sealer_detach(db.cat);
}

// Verify a row rolled back to a savepoint does not count toward the
// seal, so the row that fills a row group queues it, with no scan
// (../COLSTORE.md §10.4; dg issue 48), with row groups of 100 rows.
// 1. Attach a sealer. In a transaction, insert a row, and one more by
//    tbl_insert_arbiter after a savepoint; roll back to it. Commit, or
//    prepare and COMMIT PREPARED: one row.
// 2. Commit 98 rows: 99 are no row group.
// 3. Commit one more: the 100 rows are sealed.
TEST_CASE("a row rolled back to a savepoint does not count to the seal") {
  for (bool prepared : {false, true}) {
    CAPTURE(prepared);
    col_db_t db(100);
    db.begin();
    uint64_t c = make(db, "c", true);
    db.commit();
    attach_sealer(db);
    // 1. A row kept, and a row rolled back.
    sm3::session_t *ss2 = nullptr;
    REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
    REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
    row_t r(0, "kept"), gone(1000, "gone");
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
    int mark = sm3::savepoint(ss2);
    REQUIRE(mark > 0);
    REQUIRE_MESSAGE(sm3::tbl_insert_arbiter(t, gone.d, gone.null, {}, id) == 0,
                    sm1::errmsg());
    REQUIRE_MESSAGE(sm3::rollback(ss2, mark) == 0, sm1::errmsg());
    sm3::tbl_close(t);
    if (prepared) {
      REQUIRE_MESSAGE(sm3::prepare(ss2, "g") == 0, sm1::errmsg());
      REQUIRE_MESSAGE(sm3::commit_prepared(db.ss, "g") == 0, sm1::errmsg());
    } else {
      REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
    }
    // 2. Not yet.
    insert_rows(db, c, 1, 99);
    sm3::sealer_wait_idle(db.cat);
    CHECK(row_groups(db, c) == 0);
    // 3. Now, with no scan between.
    insert_rows(db, c, 99, 100);
    sm3::sealer_wait_idle(db.cat);
    CHECK(row_groups(db, c) == 1);
    CHECK(rg_rows(db, c) == 100);
    sm3::sealer_detach(db.cat);
    sm3::session_close(ss2);
  }
}

// Verify a savepoint forgotten keeps its rows' count, and gives it to
// the savepoint outside it, whose rollback drops it, with row groups
// of 100 rows.
// 1. Attach a sealer. Insert 10 rows; under savepoint 1, 20 more; under
//    savepoint 2, 30 more. Forget 2, and roll back to 1: 10 rows.
// 2. Insert 15 under savepoint 1, still set, and forget it: 25 rows.
// 3. Insert 5 under a savepoint the commit finds set: 30 rows.
// 4. Commit 69 rows: 99 are no row group.
// 5. Commit one more: the 100 rows are sealed.
TEST_CASE("a savepoint's rows count to the seal as its release says") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  attach_sealer(db);
  int next = 0;
  db.begin();
  auto insert = [&](int n) {
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    for (int i = 0; i < n; i++) {
      row_t r(next++, "s");
      uint64_t id = 0;
      REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
    }
    sm3::tbl_close(t);
  };
  // 1. Forgotten inside, rolled back outside.
  insert(10);
  REQUIRE(sm3::savepoint(db.ss) == 1);
  insert(20);
  REQUIRE(sm3::savepoint(db.ss) == 2);
  insert(30);
  REQUIRE(sm3::forget(db.ss, 2) == 0);
  REQUIRE_MESSAGE(sm3::rollback(db.ss, 1) == 0, sm1::errmsg());
  // 2. Forgotten, with rows outside it.
  insert(15);
  REQUIRE(sm3::forget(db.ss, 1) == 0);
  // 3. Still set at the commit.
  REQUIRE(sm3::savepoint(db.ss) == 1);
  insert(5);
  db.commit();
  // 4. Not yet.
  insert_rows(db, c, 1000, 1069);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  // 5. Now.
  insert_rows(db, c, 1069, 1070);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 1);
  CHECK(rg_rows(db, c) == 100);
  sm3::sealer_detach(db.cat);
}

// Verify a delete rolled back to a savepoint does not count toward RG
// compaction (../COLSTORE.md §11.1), with row groups of 100 rows.
// 1. Attach a sealer; load 100 rows: one row group.
// 2. Delete 10 rows under a savepoint, roll back to it, and commit.
// 3. Delete 19 rows: not yet a fifth; the version stays.
// 4. Delete one more: the row group is compacted, with no scan after.
TEST_CASE("a delete rolled back to a savepoint does not count to RG "
          "compaction") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The row group.
  attach_sealer(db);
  load_rows(db, c, 100);
  std::vector<rgv_t> rgs = rg_ids(db, c);
  REQUIRE(rgs.size() == 1);
  // 2. Ten deletes undone.
  std::vector<std::pair<sm3::place_t, uint64_t>> names;
  for (int a = 0; a < 10; a++) {
    names.push_back(where(db, c, a));
  }
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE(sm3::savepoint(db.ss) == 1);
  for (auto [rg, id] : names) {
    REQUIRE_MESSAGE(sm3::tbl_delete_at(t, rg, id) == 0, sm1::errmsg());
  }
  REQUIRE_MESSAGE(sm3::rollback(db.ss, 1) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  // 3. Not yet.
  delete_rows(db, c, 0, 19);
  sm3::sealer_wait_idle(db.cat);
  CHECK(rg_ids(db, c) == rgs);
  // 4. Now.
  delete_rows(db, c, 19, 20);
  sm3::sealer_wait_idle(db.cat);
  CHECK(rg_ids(db, c) != rgs);
  CHECK(rg_rows(db, c) == 80);
  sm3::sealer_detach(db.cat);
}

// Verify a row group full at its bytes is compacted, not eliminated,
// while half of its own rows live, and eliminated under half
// (../COLSTORE.md §11.3).
// 1. Row groups full at 100 rows' bytes; seal 100 rows of 1,000
//    bytes; attach a sealer.
// 2. Delete 25 rows, then scan: the sealer compacts the row group
//    into version 1, of 75 rows.
// 3. Delete 30 more, then scan: 45 live, under half of 100: the
//    sealer eliminates it, and its rows are in the delta store.
TEST_CASE("a row group full at its bytes is eliminated under half its rows") {
  col_db_t db;
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 100 * wide_bytes(1000)) == 0);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The row group; the sealer.
  insert_wide(db, c, 0, 100, 1000);
  REQUIRE(seal(db.ss, c));
  std::vector<rgv_t> first = rg_ids(db, c);
  REQUIRE(first.size() == 1);
  attach_sealer(db);
  // 2. Compacted.
  delete_in(db, c, first[0], 25);
  scan_rows(db, c);
  sm3::sealer_wait_idle(db.cat);
  std::vector<rgv_t> next = rg_ids(db, c);
  REQUIRE(next.size() == 1);
  CHECK(next[0].ver == 1);
  CHECK(rg_rows(db, c) == 75);
  // 3. Eliminated.
  delete_in(db, c, next[0], 30);
  scan_rows(db, c);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, c) == 0);
  CHECK(scan_rows(db, c).size() == 45);
  sm3::sealer_detach(db.cat);
}

namespace {

/* What a filter gave: the rows it marked, and its batches. */
struct filtered_t {
  size_t matched = 0;       /* rows with match 1 */
  size_t rows = 0;          /* rows in all batches */
  size_t rg_batches = 0;    /* batches of a row group */
  size_t delta_rows = 0;    /* rows of delta batches */
  size_t inexact = 0;       /* row group batches that are not exact */
  size_t delta_inexact = 0; /* delta batches that are not exact */
  std::set<uint64_t> ids;   /* the _ids marked */
  int rc = 0;               /* 0, or -1 with sm1::errnum() set */
};

/* Read the batches of filter f to their end, into out; f is closed. */
void drain(sm3::col_filter_t *f, filtered_t &out) {
  while (0 == out.rc) {
    sm3::col_batch_t b;
    int rc = sm3::tbl_filter_next(f, b);
    if (1 == rc) {
      break;
    }
    if (rc < 0) {
      out.rc = -1;
      break;
    }
    out.rows += b.n;
    if (0 == b.rg_id) {
      out.delta_rows += b.n;
      out.delta_inexact += !b.exact;
    } else {
      out.rg_batches++;
      out.inexact += !b.exact;
    }
    for (uint32_t i = 0; i < b.n; i++) {
      if (b.match[i]) {
        out.matched++;
        CHECK(out.ids.insert(b.ids[i]).second);
      }
    }
  }
  sm3::tbl_filter_close(f);
}

/*
 * Open a filter of c with program on attnums, and read it to its end,
 * in a transaction of its own.
 */
filtered_t run_filter(col_db_t &db, uint64_t c, std::string_view program,
                      std::vector<int32_t> attnums,
                      std::vector<sm3::col_bound_t> bounds = {},
                      uint64_t first = 0, uint64_t last = UINT64_MAX,
                      std::vector<sm3::col_bound_t> keyed = {}) {
  filtered_t out;
  db.begin(sm1::xctlevel_t::repeatable_read);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::col_filter_t *f = nullptr;
  out.rc =
      sm3::tbl_filter_open(t, program, std::move(attnums), std::move(bounds),
                           std::move(keyed), first, last, f);
  drain(f, out);
  sm3::tbl_close(t);
  REQUIRE(sm3::abort(db.ss) == 0);
  return out;
}

/* run_filter by predicates on columns. */
filtered_t run_cols(col_db_t &db, uint64_t c, const sm3::col_filters_t &fs,
                    uint64_t first = 0, uint64_t last = UINT64_MAX) {
  filtered_t out;
  db.begin(sm1::xctlevel_t::repeatable_read);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::col_filter_t *f = nullptr;
  out.rc = sm3::tbl_filter_open(t, fs, first, last, f);
  drain(f, out);
  sm3::tbl_close(t);
  REQUIRE(sm3::abort(db.ss) == 0);
  return out;
}

/* The bound a = v on column a (attnum 0), as a scan takes it. */
sm3::col_bound_t a_equals(int32_t v) {
  sm3::col_bound_t eq{0, {}};
  std::string k, d(4, '\0');
  memcpy(d.data(), &v, 4);
  REQUIRE(sm2::type_int4.key_encode(d, -1, nullptr, k) == 0);
  eq.bound.has_lo = eq.bound.has_hi = true;
  eq.bound.lo = eq.bound.hi = k;
  return eq;
}

} // namespace

// Verify a filter marks the rows a program is true on, and the bound's
// zonemap skips the row groups that cannot match before the program runs.
// 1. Load two row groups and R / 2 delta rows, a = 0 .. 2.5R - 1.
// 2. select count(*) where a = 10, with the bound a = 10: one row,
//    one row group read, and the delta rows tested.
// 3. The same with no bound: one row, both row groups read.
// 4. a % 3 = 0 marks a third of the rows, row groups and delta alike.
TEST_CASE("a filter marks the rows a program is true on") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  const int n = 2 * rg_n + rg_n / 2;
  load_rows(db, c, n);
  const std::string eq10 = "(fn [a:i32.v] (cmp.eq.i32.vv a (splat.i32 10)))";
  // 2. With the bound.
  filtered_t f = run_filter(db, c, eq10, {0}, {a_equals(10)});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(1 == f.matched);
  CHECK(1 == f.rg_batches);
  CHECK(size_t(rg_n / 2) == f.delta_rows);
  // 3. With none.
  f = run_filter(db, c, eq10, {0});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(1 == f.matched);
  CHECK(2 == f.rg_batches);
  CHECK(size_t(n) == f.rows);
  // 4. A program the bound cannot help.
  f = run_filter(db, c,
                 "(fn [a:i32.v] (cmp.eq.i32.vv (mod.i32.vv a (splat.i32 3)) "
                 "(splat.i32 0)))",
                 {0});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(size_t((n + 2) / 3) == f.matched);
}

// Verify a deleted row is never marked and never raises, and an _id
// range limits the rows.
// 1. Load R rows, a = 0 .. R - 1; the program 100 / a = 1 fails on a = 0.
// 2. Delete a = 0 .. 29: no row fails, and the rows with a in 51 .. 100
//    are marked.
// 3. An _id range of the first 60 rows marks only those a in 51 .. 100
//    that it holds.
TEST_CASE("a filter skips deleted rows and rows out of the _id range") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The failing row.
  load_rows(db, c, rg_n);
  const std::string prog =
      "(fn [a:i32.v] (cmp.eq.i32.vv (div.i32.vv (splat.i32 100) a) "
      "(splat.i32 1)))";
  filtered_t f = run_filter(db, c, prog, {0});
  CHECK(-1 == f.rc);
  // 2. Without it.
  delete_rows(db, c, 0, 30);
  f = run_filter(db, c, prog, {0});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(50 == f.matched);
  // 3. An _id range. The loader draws _ids from 1 in the order of a.
  f = run_filter(db, c, prog, {0}, {}, 1, 61);
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(10 == f.matched); // a = 51 .. 60: ids 52 .. 61
}

namespace {

/* Make the table n (x int4, y int8, both null allowed); its oid. */
uint64_t make_nulls(col_db_t &db) {
  std::vector<sm3::column_spec_t> cols = {
      {"x", sm2::type_int4.code, -1, false},
      {"y", sm2::type_int8.code, -1, false}};
  uint64_t oid = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "n", cols, oid,
                            {.column_store = true}) == 0);
  return oid;
}

} // namespace

// Verify null rows are never marked, a column of few values is read
// the same, and a program of two columns works.
// 1. Load 2R rows, with x null where i % 5 is 0, and y = i % 7.
// 2. x < 10 marks x = 1 .. 9 except 5: 8 rows. A null is not true.
// 3. x < 10 and y = 3 marks the rows of both.
TEST_CASE("a filter does not mark a null, and reads two columns") {
  col_db_t db;
  db.begin();
  uint64_t c = make_nulls(db);
  db.commit();
  // 1. The rows.
  const int n = 2 * rg_n;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  size_t both = 0;
  for (int i = 0; i < n; i++) {
    sm2::datum_t d[2] = {sm2::datum_from_int32(i),
                         sm2::datum_from_int64(i % 7)};
    bool null[2] = {0 == i % 5, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
    both += !null[0] && i < 10 && 3 == i % 7;
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. One column.
  filtered_t f =
      run_filter(db, c, "(fn [x:i32.v] (cmp.lt.i32.vv x (splat.i32 10)))", {0});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(8 == f.matched);
  // 3. Two columns.
  f = run_filter(db, c,
                 "(fn [x:i32.v y:i64.v] (and.bool.vv "
                 "(cmp.lt.i32.vv x (splat.i32 10)) "
                 "(cmp.eq.i64.vv y (splat.i64 3))))",
                 {0, 1});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(both == f.matched);
}

// Verify a filter refuses a program that does not fit.
// 1. A parameter of another type than its column.
// 2. A program of two parameters and one column.
// 3. A column of a type the language has not.
// 4. A result that is not a vector of bool.
// 5. A program that does not compile.
// 6. A row store table.
TEST_CASE("a filter refuses a program that does not fit its columns") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  uint64_t r = make(db, "r", false);
  db.commit();
  load_rows(db, c, 10);
  // 1. i64 against int4.
  filtered_t f =
      run_filter(db, c, "(fn [a:i64.v] (cmp.eq.i64.vv a (splat.i64 1)))", {0});
  CHECK(-1 == f.rc);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  // 2. Two parameters.
  f = run_filter(db, c, "(fn [a:i32.v b:i32.v] (cmp.eq.i32.vv a b))", {0});
  CHECK(-1 == f.rc);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  // 3. The text column.
  f = run_filter(db, c, "(fn [b:i32.v] (cmp.eq.i32.vv b b))", {1});
  CHECK(-1 == f.rc);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  // 4. An i32 result.
  f = run_filter(db, c, "(fn [a:i32.v] (add.i32.vv a a))", {0});
  CHECK(-1 == f.rc);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  // 5. No program.
  f = run_filter(db, c, "(fn [a:i32.v] (cmp.eq.i32.vv a", {0});
  CHECK(-1 == f.rc);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
  // 6. A row store table.
  f = run_filter(db, r, "(fn [a:i32.v] (cmp.eq.i32.vv a a))", {0});
  CHECK(-1 == f.rc);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
}

// Verify a filter reads only the row groups whose zonemap covers the value
// and whose filter may hold it.
// 1. Load 2R rows, x = 2i: even, so 11 is in both zonemaps' range and in
//    neither row group.
// 2. x = 11 with the bound: no row group is read, and no row is marked.
// 3. x = 10 with the bound: the first row group alone, one row marked.
// 4. x = 10 with no bound: both row groups are read, one row marked.
TEST_CASE("a filter reads only the row groups whose zonemap and filter allow") {
  col_db_t db;
  db.begin();
  uint64_t c = make_nulls(db);
  db.commit();
  // 1. The rows.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < 2 * rg_n; i++) {
    sm2::datum_t d[2] = {sm2::datum_from_int32(2 * i),
                         sm2::datum_from_int64(0)};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  auto prog = [](int v) {
    return "(fn [x:i32.v] (cmp.eq.i32.vv x (splat.i32 " + std::to_string(v) +
           ")))";
  };
  // 2. Inside the range, not in the filter.
  filtered_t f = run_filter(db, c, prog(11), {0}, {a_equals(11)});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(0 == f.rg_batches);
  CHECK(0 == f.matched);
  // 3. In the first row group only.
  f = run_filter(db, c, prog(10), {0}, {a_equals(10)});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(1 == f.rg_batches);
  CHECK(1 == f.matched);
  // 4. No bound: every row group is read.
  f = run_filter(db, c, prog(10), {0});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(2 == f.rg_batches);
  CHECK(1 == f.matched);
}

namespace {

/* The key of the text v, as a bound on a text column takes it. */
std::string text_key(const std::string &v) {
  std::string k;
  REQUIRE(sm2::type_text.key_encode(v, -1, nullptr, k) == 0);
  return k;
}

/* A bound on column b (attnum 1) that is an equality, or a set. */
sm3::col_bound_t b_in(std::vector<std::string> values) {
  sm3::col_bound_t in{1, {}};
  in.bound.has_in = true;
  for (const std::string &v : values) {
    in.bound.in.push_back(text_key(v));
  }
  return in;
}

} // namespace

// Verify a text equality is tested on a dictionary's codes: exactly in
// the row groups, and not at all in the delta rows.
// 1. Load 2R + R/2 rows, b = "n" + i % 7: a dictionary of 7 values.
// 2. b = 'n3', no program: the row groups' rows with i % 7 = 3 are
//    marked, exactly; every delta row is, and not exactly.
// 3. b = 'n35', inside the zonemap and in no dictionary: no row group.
// 4. b in ('n1', 'n2'): two codes, as two runs.
// 5. b >= 'n5': one run of two codes.
// 6. b = 'n3' and a < 100: the two tests together.
TEST_CASE("a filter tests a text equality on a dictionary's codes") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  const int n = 2 * rg_n + rg_n / 2;
  load_rows(db, c, n);
  // The rows of the whole table, row groups and delta rows, that a
  // test on i = a meets.
  auto in_rg = [&](auto pred) {
    size_t k = 0;
    for (int i = 0; i < n; i++) {
      k += pred(i);
    }
    return k;
  };
  // 2. An equality.
  filtered_t f = run_filter(db, c, "", {}, {}, 0, UINT64_MAX, {b_in({"n3"})});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(2 == f.rg_batches);
  CHECK(0 == f.inexact);
  CHECK(0 == f.delta_inexact);
  CHECK(in_rg([](int i) { return 3 == i % 7; }) == f.matched);
  // 3. A value no dictionary holds.
  f = run_filter(db, c, "", {}, {}, 0, UINT64_MAX, {b_in({"n35"})});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(0 == f.rg_batches);
  // 4. A set.
  f = run_filter(db, c, "", {}, {}, 0, UINT64_MAX, {b_in({"n1", "n2"})});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(in_rg([](int i) { return 1 == i % 7 || 2 == i % 7; }) == f.matched);
  // 5. A range.
  sm3::col_bound_t ge{1, {}};
  ge.bound.has_lo = true;
  ge.bound.lo = text_key("n5");
  f = run_filter(db, c, "", {}, {}, 0, UINT64_MAX, {ge});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(in_rg([](int i) { return i % 7 >= 5; }) == f.matched);
  // 6. With a program on the other column.
  f = run_filter(db, c, "(fn [a:i32.v] (cmp.lt.i32.vv a (splat.i32 100)))", {0},
                 {}, 0, UINT64_MAX, {b_in({"n3"})});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(in_rg([](int i) { return i < 100 && 3 == i % 7; }) == f.matched);
}

// Verify a text bound is tested by the key of each row where a CG has no
// dictionary, and the batch is exact.
// 1. Load R rows, b unique: its CG is plain.
// 2. b = 'u1000005': one row is marked, and the batch is exact.
// 3. b <> 'u1000005': every other row.
// 4. b > 'u1000010' and b <= 'u1000020': ten rows, by the range.
TEST_CASE("a filter tests a text bound by key on a plain CG") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  for (int i = 0; i < rg_n; i++) {
    std::string b = sm2::make_varlena("u" + std::to_string(1000000 + i));
    sm2::datum_t d[2] = {sm2::datum_from_int32(i),
                         reinterpret_cast<sm2::datum_t>(b.data())};
    bool null[2] = {false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  // 2. An equality on a value the row group holds.
  filtered_t f =
      run_filter(db, c, "", {}, {}, 0, UINT64_MAX, {b_in({"u1000005"})});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(1 == f.rg_batches);
  CHECK(0 == f.inexact);
  CHECK(1 == f.matched);
  // 3. A <> is the keyed bound of a value it must not equal.
  sm3::col_bound_t ne = b_in({"u1000005"});
  ne.negate = true;
  f = run_filter(db, c, "", {}, {}, 0, UINT64_MAX, {ne});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(0 == f.inexact);
  CHECK(size_t(rg_n) - 1 == f.matched);
  // 4. A range.
  sm3::col_bound_t range{1, {}};
  range.bound.has_lo = true;
  range.bound.lo_incl = false;
  range.bound.lo = text_key("u1000010");
  range.bound.has_hi = true;
  range.bound.hi = text_key("u1000020");
  f = run_filter(db, c, "", {}, {}, 0, UINT64_MAX, {range});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(0 == f.inexact);
  CHECK(10 == f.matched);
}

namespace {

/* A predicate: an op and its datum. */
sm3::col_pred_t pred(sm3::col_op_t op, sm2::datum_t v = 0) {
  sm3::col_pred_t p;
  p.op = op;
  p.value = v;
  return p;
}

/* An IN predicate of int4 values. */
sm3::col_pred_t in_of(std::vector<int32_t> vs) {
  sm3::col_pred_t p;
  p.op = sm3::col_op_t::in;
  for (int32_t v : vs) {
    p.in.push_back(sm2::datum_from_int32(v));
  }
  return p;
}

/* Make the table q (a int4, b int4, c int8, d float8); its oid. */
uint64_t make_four(col_db_t &db) {
  std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"b", sm2::type_int4.code, -1, true},
      {"c", sm2::type_int8.code, -1, true},
      {"d", sm2::type_float8.code, -1, true}};
  uint64_t oid = 0;
  REQUIRE(sm3::create_table(db.ss, sm3::nsp_public, "q", cols, oid,
                            {.column_store = true}) == 0);
  return oid;
}

} // namespace

// Verify a filter takes a list of predicates for each column, and
// tests them exactly.
// 1. Load 2.5R rows of q: a = i, b = i % 50, c = i % 30, d = i % 7.
// 2. b = 10 and c = 20 and d = 5, as the lists {}, {eq 10}, {eq 20},
//    {eq 5}: the rows of every batch, the delta rows too, are exact,
//    and the count is the one a loop over the rows gives.
// 3. b > 40 and b <= 44 and a < 1000, two lists on b: the same.
TEST_CASE("a filter takes a predicate list for each column") {
  col_db_t db;
  db.begin();
  uint64_t c = make_four(db);
  db.commit();
  // 1. The rows.
  const int n = 2 * rg_n + rg_n / 2;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  size_t want2 = 0, want3 = 0;
  for (int i = 0; i < n; i++) {
    sm2::datum_t d[4] = {
        sm2::datum_from_int32(i), sm2::datum_from_int32(i % 50),
        sm2::datum_from_int64(i % 30), sm2::datum_from_double(i % 7)};
    bool null[4] = {false, false, false, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
    want2 += 10 == i % 50 && 20 == i % 30 && 5 == i % 7;
    want3 += i % 50 > 40 && i % 50 <= 44 && i < 1000;
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  REQUIRE(want2 > 0);
  REQUIRE(want3 > 0);
  using sm3::col_op_t;
  // 2. One predicate on each of three columns.
  filtered_t f = run_cols(db, c,
                          {{},
                           {pred(col_op_t::eq, sm2::datum_from_int32(10))},
                           {pred(col_op_t::eq, sm2::datum_from_int64(20))},
                           {pred(col_op_t::eq, sm2::datum_from_double(5))}});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(want2 == f.matched);
  CHECK(0 == f.inexact);
  CHECK(0 == f.delta_inexact);
  CHECK(size_t(n) == f.rows);
  // 3. Two predicates on one column, and one on another.
  f = run_cols(db, c,
               {{pred(col_op_t::lt, sm2::datum_from_int32(1000))},
                {pred(col_op_t::gt, sm2::datum_from_int32(40)),
                 pred(col_op_t::le, sm2::datum_from_int32(44))}});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(want3 == f.matched);
  CHECK(0 == f.inexact);
}

// Verify the predicates of a text column are tested exactly: on the
// codes of a dictionary, and on the keys of the delta rows.
// 1. Load 2.5R rows of c: a = i, b = "n" + i % 7.
// 2. a < 100 and b = 'n3': the rows with i % 7 = 3.
// 3. b <> 'n3': the other rows, delta rows too.
TEST_CASE("a filter tests a text predicate on the codes") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  const int n = 2 * rg_n + rg_n / 2;
  load_rows(db, c, n);
  using sm3::col_op_t;
  std::string n3 = sm2::make_varlena("n3");
  const sm2::datum_t d3 = reinterpret_cast<sm2::datum_t>(n3.data());
  // 2. A number and a text.
  filtered_t f = run_cols(db, c,
                          {{pred(col_op_t::lt, sm2::datum_from_int32(100))},
                           {pred(col_op_t::eq, d3)}});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  size_t want = 0;
  for (int i = 0; i < 100; i++) {
    want += 3 == i % 7;
  }
  CHECK(want == f.matched);
  CHECK(0 == f.inexact);
  CHECK(0 == f.delta_inexact);
  // 3. Not equal.
  f = run_cols(db, c, {{}, {pred(col_op_t::ne, d3)}});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  size_t others = 0;
  for (int i = 0; i < n; i++) {
    others += 3 != i % 7;
  }
  CHECK(others == f.matched);
  CHECK(0 == f.inexact);
  CHECK(0 == f.delta_inexact);
}

// Verify nulls, IN, <> and the null tests of a numeric column.
// 1. Load 2R rows of n: x = i, null where i % 5 is 0.
// 2. x in (1, 2, 3, 5, 6): 5 is null, so four rows; an empty set none.
// 3. x <> 7: every row with a value but 7.
// 4. IS NULL and IS NOT NULL.
// 5. x >= 10 and x <= 20: eight rows, the multiples of 5 are null.
TEST_CASE("a filter's predicates on a column with nulls") {
  col_db_t db;
  db.begin();
  uint64_t c = make_nulls(db);
  db.commit();
  // 1. The rows.
  const int n = 2 * rg_n;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  sm3::loader_t *l = nullptr;
  REQUIRE(sm3::tbl_load_open(t, l) == 0);
  size_t nulls = 0;
  for (int i = 0; i < n; i++) {
    sm2::datum_t d[2] = {sm2::datum_from_int32(i), sm2::datum_from_int64(0)};
    bool null[2] = {0 == i % 5, false};
    uint64_t id = 0;
    REQUIRE(sm3::tbl_load_add(l, d, null, id) == 0);
    nulls += null[0];
  }
  REQUIRE(sm3::tbl_load_close(l) == 0);
  sm3::tbl_close(t);
  db.commit();
  using sm3::col_op_t;
  auto matched = [&](std::vector<sm3::col_pred_t> ps) {
    filtered_t f = run_cols(db, c, {std::move(ps)});
    REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
    CHECK(0 == f.inexact);
    return f.matched;
  };
  // 2. A set.
  CHECK(4 == matched({in_of({1, 2, 3, 5, 6})}));
  CHECK(0 == matched({in_of({})}));
  // 3. Not equal.
  CHECK(size_t(n) - nulls - 1 ==
        matched({pred(col_op_t::ne, sm2::datum_from_int32(7))}));
  // 4. The null tests.
  CHECK(nulls == matched({pred(col_op_t::is_null)}));
  CHECK(size_t(n) - nulls == matched({pred(col_op_t::not_null)}));
  // 5. A range.
  CHECK(8 == matched({pred(col_op_t::ge, sm2::datum_from_int32(10)),
                      pred(col_op_t::le, sm2::datum_from_int32(20))}));
}

// Verify a filter list for a column the table has not, and a table with
// no column store, are refused.
// 1. Three lists for a table of two columns.
TEST_CASE("a filter refuses a list for a column that is not there") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  filtered_t f = run_cols(db, c, {{}, {}, {}});
  CHECK(-1 == f.rc);
  CHECK(sm1::SM_ERR_INVALID == sm1::errnum());
}

// Verify a filter reads a column added after the seal as its missing
// value, for a number and for a text, and as null with none.
// 1. Load 1.5R rows of c, then ADD COLUMN z int4 missing 42, t text
//    missing 'old', and w int4 with none.
// 2. z = 42 marks every row; z = 7 none.
// 3. t = 'old' every row, t <> 'old' none, t = 'new' none.
// 4. w IS NULL every row; w = 1 none.
TEST_CASE("a filter reads a column added after the seal") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows, and the columns.
  const int n = rg_n + rg_n / 2;
  load_rows(db, c, n);
  int32_t v42 = 42;
  std::string z_missing(reinterpret_cast<const char *>(&v42), 4);
  std::string t_missing = sm2::make_varlena("old");
  db.begin();
  REQUIRE(sm3::add_column(db.ss, c, {"z", sm2::type_int4.code, -1, false},
                          std::string_view(z_missing)) == 0);
  REQUIRE(sm3::add_column(db.ss, c, {"t", sm2::type_text.code, -1, false},
                          std::string_view(t_missing)) == 0);
  REQUIRE(sm3::add_column(db.ss, c, {"w", sm2::type_int4.code, -1, false},
                          std::nullopt) == 0);
  db.commit();
  using sm3::col_op_t;
  auto of = [&](size_t col, sm3::col_pred_t p) {
    sm3::col_filters_t fs(col + 1);
    fs[col].push_back(std::move(p));
    filtered_t f = run_cols(db, c, fs);
    REQUIRE_MESSAGE(0 == f.rc, std::string(sm1::errmsg()));
    CHECK(0 == f.inexact);
    return f.matched;
  };
  // (an error message is read before the next call)
  // 2. A number.
  CHECK(size_t(n) == of(2, pred(col_op_t::eq, sm2::datum_from_int32(42))));
  CHECK(0 == of(2, pred(col_op_t::eq, sm2::datum_from_int32(7))));
  // 3. A text.
  auto text = [](const std::string &v) {
    return reinterpret_cast<sm2::datum_t>(v.data());
  };
  std::string old = sm2::make_varlena("old"), fresh = sm2::make_varlena("new");
  CHECK(size_t(n) == of(3, pred(col_op_t::eq, text(old))));
  CHECK(0 == of(3, pred(col_op_t::ne, text(old))));
  CHECK(0 == of(3, pred(col_op_t::eq, text(fresh))));
  // 4. No missing value: null.
  CHECK(size_t(n) == of(4, pred(col_op_t::is_null)));
  CHECK(0 == of(4, pred(col_op_t::eq, sm2::datum_from_int32(1))));
}

// Verify a seal after a filter opens does not hide the reader's rows.
// 1. Put R rows in the delta store, unsealed.
// 2. A READ COMMITTED reader opens a filter with no program.
// 3. Another session seals the rows before the reader fetches.
// 4. The filter marks each of the R rows once.
TEST_CASE("a seal after a filter opens does not hide rows from it") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  insert_rows(db, c, 0, rg_n);
  CHECK(row_groups(db, c) == 0);
  // 2. The reader.
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::col_filter_t *f = nullptr;
  REQUIRE(sm3::tbl_filter_open(t, "", {}, {}, {}, 0, UINT64_MAX, f) == 0);
  // 3. The seal.
  CHECK(seal(db.ss, c));
  // 4. Each row once.
  filtered_t out;
  drain(f, out);
  CHECK(0 == out.rc);
  CHECK(size_t(rg_n) == out.matched);
  sm3::tbl_close(t);
  REQUIRE(sm3::commit(ss2) == 0);
  sm3::session_close(ss2);
}

// Verify each scan of a column store table, opened under READ COMMITTED
// with no statement, reads its row group list and its delta store at one
// snapshot, though a seal runs between the two opens (ISSUE.md 1.24),
// with row groups of 100 rows.
// 1. For each of the three opens, make a table and put 150 rows in its
//    delta store, unsealed.
// 2. A READ COMMITTED reader, with no statement, opens the scan; between
//    its two opens, another session seals 100 of the rows.
// 3. The scan gives each of the 150 rows once: none lost, none twice.
TEST_CASE("a scan with no statement reads past a seal between its opens") {
  col_db_t db(100);
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  enum class open_t { columns, filtered, filter };
  for (open_t how : {open_t::columns, open_t::filtered, open_t::filter}) {
    CAPTURE(static_cast<int>(how));
    // 1. The rows.
    db.begin();
    uint64_t c = make(db, ("c" + std::to_string(int(how))).c_str(), true);
    db.commit();
    insert_rows(db, c, 0, 150);
    REQUIRE(row_groups(db, c) == 0);
    // 2. The reader, and the seal between its opens.
    bool sealed = false;
    sm3::col_open_hook = [&] {
      if (!sealed) {
        sealed = seal(ss2, c);
      }
    };
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    std::set<uint64_t> ids;
    size_t rows = 0;
    if (how == open_t::filter) {
      sm3::col_filter_t *f = nullptr;
      REQUIRE(sm3::tbl_filter_open(t, "", {}, {}, {}, 0, UINT64_MAX, f) == 0);
      filtered_t out;
      drain(f, out);
      REQUIRE(0 == out.rc);
      rows = out.matched;
      ids = out.ids;
    } else {
      sm3::scan_t *scan = nullptr;
      REQUIRE_MESSAGE(
          (how == open_t::columns
               ? sm3::tbl_scan_columns(t, {}, {}, 0, UINT64_MAX, scan)
               : sm3::tbl_scan_filtered(t, {}, {}, 0, UINT64_MAX, scan)) == 0,
          sm1::errmsg());
      uint64_t id;
      std::string_view tuple;
      while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
        rows++;
        ids.insert(id);
      }
      sm3::tbl_scanend(scan);
    }
    sm3::col_open_hook = nullptr;
    sm3::tbl_close(t);
    db.commit();
    CHECK(sealed);
    CHECK(row_groups(db, c) == 1);
    // 3. Each row once.
    CHECK(rows == 150);
    CHECK(ids.size() == 150);
  }
  sm3::session_close(ss2);
}

// Verify that a scan with no statement reads its row groups at the
// snapshot of its opens: a row another session updates after them is
// read once (ISSUE.md 1.25).
// 1. Load 150 rows, and seal 100 of them into a row group.
// 2. Find a row of the row group: a scan reads the row groups first.
// 3. Open each of the three scans at READ COMMITTED with no statement.
// 4. From another session, update that row, and commit.
// 5. Read the scan: each of the 150 rows once.
TEST_CASE("a scan with no statement reads past an update after its opens") {
  col_db_t db(100);
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  enum class open_t { columns, filtered, filter };
  for (open_t how : {open_t::columns, open_t::filtered, open_t::filter}) {
    CAPTURE(static_cast<int>(how));
    // 1. The rows.
    db.begin();
    uint64_t c = make(db, ("u" + std::to_string(int(how))).c_str(), true);
    db.commit();
    insert_rows(db, c, 0, 150);
    REQUIRE(seal(ss2, c));
    REQUIRE(row_groups(db, c) == 1);
    // 2. A row of the row group.
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    sm3::scan_t *scan = nullptr;
    REQUIRE(sm3::tbl_scan_columns(t, {}, {}, 0, UINT64_MAX, scan) == 0);
    uint64_t target = 0;
    std::string_view tuple;
    REQUIRE(sm3::tbl_scannxt(scan, target, tuple) == 0);
    sm3::tbl_scanend(scan);
    scan = nullptr;
    sm3::tbl_close(t);
    db.commit();
    // 3. The reader's scan.
    db.begin();
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    sm3::col_filter_t *f = nullptr;
    if (how == open_t::filter) {
      REQUIRE(sm3::tbl_filter_open(t, "", {}, {}, {}, 0, UINT64_MAX, f) == 0);
    } else {
      REQUIRE_MESSAGE(
          (how == open_t::columns
               ? sm3::tbl_scan_columns(t, {}, {}, 0, UINT64_MAX, scan)
               : sm3::tbl_scan_filtered(t, {}, {}, 0, UINT64_MAX, scan)) == 0,
          sm1::errmsg());
    }
    // 4. The update.
    REQUIRE(sm3::begin(ss2, sm1::xctlevel_t::read_committed) == 0);
    sm3::table_t *t2 = nullptr;
    REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t2) == 0);
    row_t r(-1, "updated");
    REQUIRE_MESSAGE(sm3::tbl_update(t2, target, r.d, r.null) == 0,
                    sm1::errmsg());
    sm3::tbl_close(t2);
    REQUIRE(sm3::commit(ss2) == 0);
    // 5. Each row once.
    std::set<uint64_t> ids;
    size_t rows = 0;
    if (how == open_t::filter) {
      filtered_t out;
      drain(f, out);
      REQUIRE(0 == out.rc);
      rows = out.matched;
      ids = out.ids;
    } else {
      uint64_t id;
      while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
        rows++;
        ids.insert(id);
      }
      sm3::tbl_scanend(scan);
    }
    sm3::tbl_close(t);
    db.commit();
    CHECK(rows == 150);
    CHECK(ids.size() == 150);
    CHECK(ids.count(target) == 1);
  }
  sm3::session_close(ss2);
}

// Verify that a sample with no statement reads its row groups and its
// delta store at one snapshot (ISSUE.md 1.25).
// 1. Load 150 rows into the delta store.
// 2. Sample at READ COMMITTED with no statement, and seal from another
//    session between its two reads.
// 3. The sample counts each row once: 150.
TEST_CASE("a sample with no statement reads past a seal between its reads") {
  col_db_t db(100);
  sm1::session_t *s2 = db.open();
  sm3::session_t *ss2 = nullptr;
  REQUIRE(sm3::session_open(db.cat, s2, ss2) == 0);
  // 1. The rows.
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  insert_rows(db, c, 0, 150);
  REQUIRE(row_groups(db, c) == 0);
  // 2. The sample, and the seal in it.
  bool sealed = false;
  sm3::col_open_hook = [&] {
    if (!sealed) {
      sealed = seal(ss2, c);
    }
  };
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  std::mt19937_64 rng(42);
  sm3::sample_t s;
  const int rc = sm3::sample_table(t, 1, rng, s);
  sm3::col_open_hook = nullptr;
  REQUIRE_MESSAGE(rc == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  CHECK(sealed);
  CHECK(row_groups(db, c) == 1);
  // 3. Each row once.
  CHECK(s.rows_read == 150);
  CHECK(s.live_rows == 150);
  sm3::session_close(ss2);
}

// Verify that a write of a row group's row by its place reads one key
// to find its version, not a list of every row group (ISSUE.md 2.8).
// 1. Load 300 rows into three row groups.
// 2. Find each row's place.
// 3. In one transaction, update each even row and delete each odd one,
//    counting the lists of every row group.
// 4. No list was made, and the table holds the 150 rows updated.
TEST_CASE("a write by place lists no row group") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, 300);
  REQUIRE(row_groups(db, c) == 3);
  // 2. The places.
  std::vector<std::pair<sm3::place_t, uint64_t>> at(300);
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
  uint64_t id;
  std::string_view tuple;
  while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(sm3::tbl_def(t).desc, tuple, d, null) == 0);
    at[sm2::datum_to_int32(d[0])] = {sm3::tbl_scan_place(scan), id};
  }
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  for (const auto &[place, row] : at) {
    REQUIRE(place.rg_id != 0);
  }
  // 3. The writes.
  size_t lists = 0;
  sm3::col_meta_hook = [&] { lists++; };
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int32_t a = 0; a < 300; a++) {
    if (a % 2 == 0) {
      row_t r(a, "u");
      REQUIRE_MESSAGE(
          sm3::tbl_update_at(t, at[a].first, at[a].second, r.d, r.null) == 0,
          sm1::errmsg());
    } else {
      REQUIRE_MESSAGE(sm3::tbl_delete_at(t, at[a].first, at[a].second) == 0,
                      sm1::errmsg());
    }
  }
  sm3::tbl_close(t);
  db.commit();
  sm3::col_meta_hook = nullptr;
  // 4. No list; the rows.
  CHECK(lists == 0);
  auto rows = scan_rows(db, c);
  CHECK(rows.size() == 150);
  for (const auto &[a, b] : rows) {
    CHECK(a % 2 == 0);
    CHECK(b == "u");
  }
}

// Verify a long integer IN list compiles and matches rows.
// 1. Load R + R/2 rows, a = 0 .. n - 1.
// 2. a IN (0 .. 299): the rows with a < 300, or all of them if n is less.
// 3. a IN (1000 .. 1299): no row.
TEST_CASE("a filter takes an IN list of 300 integers") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  const int n = rg_n + rg_n / 2;
  load_rows(db, c, n);
  // 2. A list that holds some rows.
  std::vector<int32_t> vs(300);
  for (int i = 0; i < 300; i++) {
    vs[i] = i;
  }
  filtered_t f = run_cols(db, c, {{in_of(vs)}});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(size_t(std::min(n, 300)) == f.matched);
  // 3. A list that holds none.
  for (int i = 0; i < 300; i++) {
    vs[i] = 1000 + i;
  }
  f = run_cols(db, c, {{in_of(vs)}});
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(size_t(std::max(0, std::min(n, 1300) - 1000)) == f.matched);
}

// Verify a program of no columns does not fail on a deleted row.
// 1. Load R rows and delete the row a = 1, of _id 2.
// 2. A constant program that divides by zero, over that _id alone.
// 3. The filter gives no error and no match.
// 4. The same program over a live row's _id fails: it is not skipped.
TEST_CASE("a filter does not run a program of no columns on a deleted row") {
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  load_rows(db, c, rg_n);
  delete_rows(db, c, 1, 2);
  // 2. The program.
  const std::string prog =
      "(fn [] (cmp.eq.i32.vv (div.i32.vv (splat.i32 1) (splat.i32 0)) "
      "(splat.i32 1)))";
  // 3. The deleted row.
  filtered_t f = run_filter(db, c, prog, {}, {}, 2, 2);
  REQUIRE_MESSAGE(0 == f.rc, sm1::errmsg());
  CHECK(0 == f.matched);
  // 4. A live row.
  f = run_filter(db, c, prog, {}, {}, 3, 3);
  CHECK(-1 == f.rc);
}

namespace {

/* The a of each row a scan of c with filters hands out, and its b. */
std::map<int32_t, std::string> scan_filtered(col_db_t &db, uint64_t c,
                                             std::vector<uint8_t> cols,
                                             const sm3::col_filters_t &fs) {
  std::map<int32_t, std::string> out;
  db.begin(sm1::xctlevel_t::repeatable_read);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE_MESSAGE(sm3::tbl_scan_filtered(t, cols, fs, 0, UINT64_MAX, scan) == 0,
                  sm1::errmsg());
  uint64_t id;
  std::string_view tuple;
  const sm3::table_def_t &def = sm3::tbl_def(t);
  int rc;
  while ((rc = sm3::tbl_scannxt(scan, id, tuple)) == 0) {
    sm2::datum_t d[2];
    bool null[2];
    REQUIRE(sm2::tup_deform(def.desc, tuple, d, null) == 0);
    std::string v = "-";
    if (!null[1]) {
      std::string_view bytes;
      REQUIRE(sm2::datum_bytes(&sm2::type_text, -1, d[1], bytes) == 0);
      v = std::string(sm2::varlena_payload(bytes));
    }
    out[null[0] ? -1 : sm2::datum_to_int32(d[0])] = v;
  }
  CHECK(rc == 1);
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
  return out;
}

} // namespace

// Verify a row cursor with filters hands out only the rows that meet
// them, of the row groups and of the delta store.
// 1. Load 2.5R rows of c: a = i, b = "n" + i % 7.
// 2. a = 10: the one row.
// 3. b = 'n3', on a dictionary's codes in the row groups and by key in
//    the delta store, and a < 100 with it.
// 4. Ask for column a only: the filter's column b is read too.
// 5. b <> 'n3': every other row, delta rows too.
// 6. A value no row holds: none.
// 7. Delete the first row of the last row group: the delta rows are still
//    tested right.
TEST_CASE("a row cursor with filters drops the rows that fail them") {
  using sm3::col_op_t;
  col_db_t db;
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  const int n = 2 * rg_n + rg_n / 2;
  load_rows(db, c, n);
  // 2. A number.
  auto rows = scan_filtered(db, c, {},
                            {{pred(col_op_t::eq, sm2::datum_from_int32(10))}});
  CHECK(1 == rows.size());
  CHECK(1 == rows.count(10));
  // 3. A text, with a number.
  std::string n3 = sm2::make_varlena("n3");
  auto text = pred(col_op_t::eq, reinterpret_cast<sm2::datum_t>(n3.data()));
  rows = scan_filtered(db, c, {}, {{}, {text}});
  size_t want = 0;
  for (int i = 0; i < n; i++) {
    want += 3 == i % 7;
  }
  CHECK(want == rows.size());
  for (const auto &[a, b] : rows) {
    CHECK(3 == a % 7);
  }
  rows = scan_filtered(
      db, c, {}, {{pred(col_op_t::lt, sm2::datum_from_int32(100))}, {text}});
  want = 0;
  for (int i = 0; i < 100; i++) {
    want += 3 == i % 7;
  }
  CHECK(want == rows.size());
  // 4. Only column a is asked for.
  rows = scan_filtered(db, c, {true, false}, {{}, {text}});
  for (const auto &[a, b] : rows) {
    // The filter's column is read, as the rows' b shows.
    CHECK(("n3" == b && 3 == a % 7));
  }
  // 5. Not equal.
  rows = scan_filtered(
      db, c, {},
      {{}, {pred(col_op_t::ne, reinterpret_cast<sm2::datum_t>(n3.data()))}});
  want = 0;
  for (int i = 0; i < n; i++) {
    want += 3 != i % 7;
  }
  CHECK(want == rows.size());
  CHECK(0 == rows.count(3));
  CHECK(1 == rows.count(n - 1));
  // 6. A value no row holds.
  rows = scan_filtered(db, c, {},
                       {{pred(col_op_t::eq, sm2::datum_from_int32(-5))}});
  CHECK(0 == rows.size());
  // 7. The first row of the last row group is deleted: its flags, as the
  //    filter leaves them, must not hide a delta row.
  auto [rg7, id7] = where(db, c, rg_n);
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  REQUIRE_MESSAGE(sm3::tbl_delete_at(t, rg7, id7) == 0, sm1::errmsg());
  sm3::tbl_close(t);
  db.commit();
  rows = scan_filtered(db, c, {}, {{}, {text}});
  want = 0;
  for (int i = 0; i < n; i++) {
    want += 3 == i % 7;
  }
  CHECK(want == rows.size());
  int last3 = n - 1;
  while (3 != last3 % 7) {
    last3--;
  }
  CHECK(1 == rows.count(last3));
  // A number's program runs on each delta row too.
  rows = scan_filtered(db, c, {},
                       {{pred(col_op_t::ge, sm2::datum_from_int32(rg_n))}});
  CHECK(size_t(n - rg_n - 1) == rows.size());
}

// Verify a batch of delta rows packs by-reference fixed values and
// varlenas as ty's vectors ask (ISSUE.md 1.8).
// 1. Insert 20 rows of w into the delta store: a uuid (by reference,
//    16 bytes), text, and bytea, with 1-byte and 4-byte headers mixed,
//    and a null in each column now and then.
// 2. Scan e, f and g in one batch.
// 3. Each uuid is the row's 16 bytes, and zero bytes where it is null.
// 4. Each varlena has its bytes, and a 4-byte header is 4-byte aligned.
TEST_CASE("a batch of delta rows packs a uuid and aligns its varlenas") {
  col_db_t db;
  db.begin();
  const uint64_t w = make_kinds(db);
  db.commit();
  // 1. The rows.
  const int n = 20;
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int i = 0; i < n; i++) {
    kinds_row_t r(i);
    uint64_t id = 0;
    REQUIRE(sm3::tbl_insert(t, r.d, r.null, id) == 0);
  }
  sm3::tbl_close(t);
  db.commit();
  // 2. The scan.
  db.begin();
  REQUIRE(sm3::tbl_open(db.ss, w, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_columns(
              t, {false, false, false, false, true, true, true, false}, {}, 0,
              UINT64_MAX, scan) == 0);
  const int32_t cols[3] = {4, 5, 6};
  ty_chunk_vec_t vecs[3]{};
  std::shared_ptr<const void> owners[3];
  std::vector<uint8_t> dead;
  REQUIRE(sm3::tbl_vec_batch_next(scan, cols, 100, vecs, owners, dead) == 0);
  REQUIRE(vecs[0].n == static_cast<uint32_t>(n));
  REQUIRE(vecs[1].n == static_cast<uint32_t>(n));
  REQUIRE(vecs[2].n == static_cast<uint32_t>(n));
  size_t aligned4 = 0;
  for (int i = 0; i < n; ++i) {
    kinds_row_t want(i);
    // 3. The uuid.
    const auto *u = static_cast<const uint8_t *>(vecs[0].values) + 16 * i;
    const bool u_null = vecs[0].flags && (vecs[0].flags[i] & TY_VEC_NULL);
    CHECK(u_null == want.null[4]);
    if (u_null) {
      for (int k = 0; k < 16; ++k)
        CHECK(u[k] == 0);
    } else {
      CHECK(0 == memcmp(u, want.e.data(), 16));
    }
    // 4. The varlenas.
    const std::string *strs[2] = {&want.f, &want.g};
    for (int c = 1; c <= 2; ++c) {
      const bool is_null = vecs[c].flags && (vecs[c].flags[i] & TY_VEC_NULL);
      CHECK(is_null == want.null[4 + c]);
      if (is_null)
        continue;
      const char *p = static_cast<const char *const *>(vecs[c].values)[i];
      CHECK(0 == memcmp(p, strs[c - 1]->data(), strs[c - 1]->size()));
      // A 1-byte header has its low bit set; a 4-byte one has it clear.
      if (!(static_cast<uint8_t>(p[0]) & 1)) {
        CHECK(reinterpret_cast<uintptr_t>(p) % 4 == 0);
        ++aligned4;
      }
    }
  }
  // The rows did hold 4-byte headers, among 1-byte ones.
  CHECK(aligned4 > 0);
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
}

// Verify a batch scan that names a column twice gives both its vector
// (ISSUE.md 1.8).
// 1. Load a row group and 5 delta rows of c, and scan column a twice.
// 2. Both sealed vectors share the same owner and values.
// 3. Both delta vectors share the same owner and values.
TEST_CASE("a batch scan of one column twice gives it twice") {
  col_db_t db;
  db.begin();
  const uint64_t c = make(db, "twice", true);
  db.commit();
  // 1. The row group and delta rows.
  load_rows(db, c, rg_n);
  REQUIRE(row_groups(db, c) == 1);
  insert_rows(db, c, rg_n, rg_n + 5);
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_columns(t, {true, false}, {}, 0, UINT64_MAX, scan) ==
          0);
  const int32_t cols[2] = {0, 0};
  ty_chunk_vec_t vecs[2]{};
  std::shared_ptr<const void> owners[2];
  std::vector<uint8_t> dead;
  REQUIRE(sm3::tbl_vec_batch_next(scan, cols, 10, vecs, owners, dead) == 0);
  // 2. The sealed rows share the vector.
  REQUIRE(vecs[0].n == static_cast<uint32_t>(rg_n));
  REQUIRE(vecs[1].n == static_cast<uint32_t>(rg_n));
  CHECK(owners[0] == owners[1]);
  CHECK(vecs[0].values == vecs[1].values);
  CHECK(vecs[1].flags == nullptr);
  int32_t last;
  memcpy(&last,
         static_cast<const uint8_t *>(vecs[1].values) +
             sizeof(int32_t) * (rg_n - 1),
         sizeof(last));
  CHECK(last == rg_n - 1);
  // 3. The delta rows share the vector too.
  REQUIRE(sm3::tbl_vec_batch_next(scan, cols, 10, vecs, owners, dead) == 0);
  REQUIRE(vecs[0].n == 5);
  REQUIRE(vecs[1].n == 5);
  CHECK(owners[0] == owners[1]);
  CHECK(vecs[0].values == vecs[1].values);
  CHECK(vecs[1].flags == nullptr);
  memcpy(&last,
         static_cast<const uint8_t *>(vecs[1].values) + sizeof(int32_t) * 4,
         sizeof(last));
  CHECK(last == rg_n + 4);
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  db.commit();
}

namespace {

/* Whether done() is true within 10 s. */
bool soon(const std::function<bool()> &done) {
  for (int i = 0; i < 200; i++) {
    if (done()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return done();
}

} // namespace

// Verify that a wait for the sealer ends when the sealer is detached, though
// a job of its is not done (ISSUE.md 1.14).
// 1. Lock a table EX, attach a sealer, and queue the table: its job waits
//    for the lock.
// 2. A thread waits for the sealer to be idle, and does not end.
// 3. Detach the sealer: the wait ends.
TEST_CASE("a detach of the sealer ends a wait for it") {
  col_db_t db(100);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  insert_rows(db, c, 0, 100);
  // 1.
  sm3::session_t *lock = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), lock) == 0);
  REQUIRE(sm3::begin(lock, sm1::xctlevel_t::read_committed) == 0);
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(lock, c, sm1::SM_LOCKMODE_EX, t) == 0);
  sm3::tbl_close(t);
  attach_sealer(db);
  sm3::sealer_enqueue(db.cat, c);
  // 2.
  std::atomic<bool> ended{false};
  std::thread waiter([&] {
    sm3::sealer_wait_idle(db.cat);
    ended = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK_FALSE(ended);
  // 3. In a thread of its own: a detach that waits for the waiter hangs.
  std::thread detacher([&] { sm3::sealer_detach(db.cat); });
  const bool done = soon([&] { return ended.load(); });
  if (!done) {
    // Neither thread can be joined.
    MESSAGE("the wait for the sealer did not end");
    abort();
  }
  waiter.join();
  detacher.join();
  REQUIRE(sm3::commit(lock) == 0);
  sm3::session_close(lock);
}

// Verify that a job of a locked table waits by itself: the sealer does
// the other tables' jobs meanwhile, and that one once the lock is gone
// (ISSUE.md 1.34). For a seal, a compaction, a cleanup, and the first
// pass after a restart, each of table x:
// 1. Make x ready for the job, and y with a row group's rows to seal.
//    For the cleanup, a snapshot older than x's compaction keeps it
//    waiting. For the first pass, x is compacted by hand.
// 2. Attach a sealer. For the first pass, lock x EX before; for the
//    others, let the first pass end, and then lock x and queue its job.
// 3. Queue y: it is sealed while x is locked, and x's job is not done.
// 4. Let the lock and the snapshot go: x's job is done.
TEST_CASE("a locked table stops only its own job of the sealer") {
  enum kind_t { seal_x, compact_x, cleanup_x, first_pass_x };
  constexpr int r = 100;
  for (kind_t kind : {seal_x, compact_x, cleanup_x, first_pass_x}) {
    CAPTURE(int(kind));
    // 1. The tables, and the job's work.
    col_db_t db(r);
    db.begin();
    uint64_t x = make(db, "x", true);
    uint64_t y = make(db, "y", true);
    uint64_t none = make(db, "none", true);
    db.commit();
    insert_rows(db, y, 0, r);
    sm3::session_t *lock = nullptr, *old = nullptr;
    REQUIRE(sm3::session_open(db.cat, db.open(), lock) == 0);
    REQUIRE(sm3::session_open(db.cat, db.open(), old) == 0);
    rgv_t v0;
    if (kind == seal_x) {
      insert_rows(db, x, 0, r);
    } else {
      load_rows(db, x, r);
      v0 = rgv(where(db, x, r / 2).first);
      delete_rows(db, x, 0, r / 5);
    }
    if (kind == first_pass_x) {
      REQUIRE(compact(old, x, v0));
    }
    auto lock_x = [&] {
      REQUIRE(sm3::begin(lock, sm1::xctlevel_t::read_committed) == 0);
      sm3::table_t *t = nullptr;
      REQUIRE(sm3::tbl_open(lock, x, sm1::SM_LOCKMODE_EX, t) == 0);
      sm3::tbl_close(t);
    };
    // Whether x's job is done; x must not be locked.
    auto x_done = [&] {
      return kind == seal_x      ? row_groups(db, x) == 1
             : kind == compact_x ? !(rgv(where(db, x, r / 2).first) == v0)
                                 : deletes_of(db, x, v0) == 0;
    };
    // 2. The sealer, x's lock, and x's job.
    if (kind == first_pass_x) {
      lock_x();
      attach_sealer(db);
    } else {
      attach_sealer(db);
      sm3::sealer_enqueue(db.cat, none);
      sm3::sealer_wait_idle(db.cat);
      if (kind == cleanup_x) {
        REQUIRE(sm3::begin(old, sm1::xctlevel_t::repeatable_read) == 0);
        // Not y: a scan of its rows would queue its seal.
        where_in(old, none, 0);
        sm3::sealer_enqueue_rg(db.cat, x, v0.rg_id, v0.ver);
        sm3::sealer_wait_idle(db.cat);
        REQUIRE(deletes_of(db, x, v0) != 0);
      }
      lock_x();
      if (kind == seal_x) {
        sm3::sealer_enqueue(db.cat, x);
      } else if (kind == compact_x) {
        sm3::sealer_enqueue_rg(db.cat, x, v0.rg_id, v0.ver);
      } else {
        // The cleanups are tried each second.
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
      }
    }
    REQUIRE(row_groups(db, y) == 0);
    // 3. y's seal goes ahead.
    sm3::sealer_enqueue(db.cat, y);
    CHECK(soon([&] { return row_groups(db, y) == 1; }));
    // 4. x's, once it may.
    if (kind == cleanup_x) {
      REQUIRE(sm3::commit(old) == 0);
    }
    REQUIRE(sm3::commit(lock) == 0);
    CHECK(soon(x_done));
    sm3::sealer_detach(db.cat);
    sm3::session_close(old);
    sm3::session_close(lock);
  }
}

// Verify that a job is kept when no session can be opened for it.
// 1. Attach a sealer whose sessions fail to open while a flag is set.
// 2. Set the flag, and queue a table with a row group's rows: after
//    three tries it is not sealed.
// 3. Clear the flag: it is sealed, with no more rows put.
TEST_CASE("the sealer keeps a job whose session does not open") {
  constexpr int r = 100;
  col_db_t db(r);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  insert_rows(db, c, 0, r);
  // 1. The sealer.
  std::atomic<bool> refuse{true};
  std::atomic<int> refused{0};
  sm1::env_t *env = db.env();
  REQUIRE(sm3::sealer_attach(db.cat, [&, env]() -> sm1::session_t * {
            if (refuse) {
              refused++;
              return nullptr;
            }
            sm1::session_t *s = nullptr;
            return sm1::opendb(env, "db", s) == 0 ? s : nullptr;
          }) == 0);
  // 2. Refused, more than once.
  sm3::sealer_enqueue(db.cat, c);
  CHECK(soon([&] { return refused >= 3; }));
  CHECK(row_groups(db, c) == 0);
  // 3. Sealed.
  refuse = false;
  CHECK(soon([&] { return row_groups(db, c) == 1; }));
  sm3::sealer_detach(db.cat);
}

// Verify a batch scan does not read the _id files, and a row scan does
// (ISSUE 2.19).
// 1. Make two row groups and five delta rows, and delete a row of the
//    first row group.
// 2. Remove the _id file of each row group from the disk.
// 3. A batch scan of a gives each live row once: the deleted row is
//    flagged, and the row counts are right.
// 4. A row scan fails, as it gives each row's _id.
TEST_CASE("a batch scan does not read the _id files") {
  constexpr int r = 100;
  col_db_t db(r);
  db.begin();
  const uint64_t c = make(db, "c", true);
  db.commit();
  // 1. The rows.
  for (int g = 0; g < 2; g++) {
    insert_rows(db, c, g * r, (g + 1) * r);
    REQUIRE(seal(db.ss, c));
  }
  insert_rows(db, c, 2 * r, 2 * r + 5);
  delete_ids(db, c, {where(db, c, 3).second});
  REQUIRE(row_groups(db, c) == 2);
  // 2. The files.
  std::vector<std::filesystem::path> gone;
  for (const auto &e :
       std::filesystem::recursive_directory_iterator(db.path())) {
    if (e.is_regular_file() && e.path().extension() == ".id" &&
        e.path().string().find("/colstore/") != std::string::npos) {
      gone.push_back(e.path());
    }
  }
  REQUIRE(gone.size() == 2);
  for (const auto &path : gone) {
    REQUIRE(std::filesystem::remove(path));
  }
  // 3. The batch scan.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  sm3::scan_t *scan = nullptr;
  REQUIRE(sm3::tbl_scan_columns(t, {true, false}, {}, 0, UINT64_MAX, scan) ==
          0);
  std::vector<int> seen(2 * r + 5, 0);
  std::vector<uint32_t> sizes;
  for (;;) {
    ty_chunk_vec_t vec{};
    std::shared_ptr<const void> owner;
    std::vector<uint8_t> dead;
    const int rc = next_vec(scan, 0, 100, vec, owner, dead);
    REQUIRE_MESSAGE(rc >= 0, sm1::errmsg());
    if (1 == rc) {
      break;
    }
    sizes.push_back(vec.n);
    for (uint32_t i = 0; i < vec.n; i++) {
      if (!dead.empty() && dead[i]) {
        continue;
      }
      int32_t a;
      memcpy(&a,
             static_cast<const uint8_t *>(vec.values) +
                 (vec.codes ? vec.codes[i] : i) * sizeof a,
             sizeof a);
      REQUIRE((a >= 0 && a < 2 * r + 5));
      seen[a]++;
    }
  }
  sm3::tbl_scanend(scan);
  CHECK(sizes == std::vector<uint32_t>{r, r, 5});
  for (int a = 0; a < 2 * r + 5; a++) {
    CHECK(seen[a] == (3 == a ? 0 : 1));
  }
  // 4. The row scan.
  REQUIRE(sm3::tbl_scan_columns(t, {true, false}, {}, 0, UINT64_MAX, scan) ==
          0);
  uint64_t id;
  std::string_view tuple;
  CHECK(sm3::tbl_scannxt(scan, id, tuple) == -1);
  sm3::tbl_scanend(scan);
  sm3::tbl_close(t);
  sm3::rollback(db.ss, 0);
}

// Verify a scan reads its row group list in batches: it holds no more than
// one, reads one if it stops early, and each row once whatever is written
// while it runs (ISSUE.md 2.26), with row groups of 10 rows.
// 1. Load 1,500 rows, 150 row groups, in one transaction.
// 2. The row group part of a scan holds no RG key at its open, and 64 at
//    its first row group. Its batches are 64, 64 and 22 row groups.
// 3. Bounds that no row group meets go through every batch, to the end.
// 4. At READ COMMITTED with no statement, and at REPEATABLE READ, a scan
//    reads its first row.
// 5. Another session deletes three rows of the last row group and compacts
//    it, so that its version 0 is retired, and loads 100 rows. The reader
//    itself loads 100 rows. All are past the first batch.
// 6. The scan goes on, and gives the 1,500 rows once each, and no other.
// 7. A new scan sees the deletes and the loads.
TEST_CASE("a scan reads its row group list in batches") {
  for (sm1::xctlevel_t level :
       {sm1::xctlevel_t::read_committed, sm1::xctlevel_t::repeatable_read}) {
    CAPTURE(static_cast<int>(level));
    col_db_t db(10);
    db.begin();
    uint64_t c = make(db, "c", true);
    db.commit();
    // 1. The row groups.
    load_rows(db, c, 1500);
    REQUIRE(row_groups(db, c) == 150);
    // 2. The batches.
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    sm3::col_scan_t *cs = nullptr;
    REQUIRE(sm3::col_scan_open(t, {}, {}, 0, UINT64_MAX, cs) == 0);
    CHECK(cs->rgs.empty());
    std::vector<size_t> sizes;
    int n = 0;
    while (sm3::col_scan_advance(cs) == 0) {
      if (cs->next == 1) {
        sizes.push_back(cs->rgs.size());
      }
      n++;
    }
    CHECK(n == 150);
    CHECK(sizes == std::vector<size_t>{64, 64, 22});
    sm3::col_scan_close(cs);
    // 3. Bounds that match nothing.
    CHECK(sm3::col_scan_open(t, {}, {}, 5000, UINT64_MAX, cs) == 0);
    CHECK(sm3::col_scan_advance(cs) == 1);
    CHECK(sm3::col_scan_advance(cs) == 1);
    sm3::col_scan_close(cs);
    sm3::tbl_close(t);
    db.commit();
    // 4. The reader's first row.
    const auto last = rgv(where(db, c, 1499).first);
    sm3::session_t *ss2 = nullptr;
    REQUIRE(sm3::session_open(db.cat, db.open(), ss2) == 0);
    REQUIRE(sm3::begin(ss2, level) == 0);
    REQUIRE(sm3::tbl_open(ss2, c, sm1::SM_LOCKMODE_IX, t) == 0);
    sm3::scan_t *scan = nullptr;
    REQUIRE(sm3::tbl_scan_columns(t, {}, {}, 0, UINT64_MAX, scan) == 0);
    std::set<uint64_t> ids;
    size_t rows = 0;
    uint64_t id;
    std::string_view tuple;
    REQUIRE(sm3::tbl_scannxt(scan, id, tuple) == 0);
    ids.insert(id);
    rows++;
    // 5. The other session's writes, and the reader's own.
    delete_rows(db, c, 1490, 1493);
    REQUIRE(compact(db.ss, c, last));
    load_rows(db, c, 100);
    sm3::loader_t *l = nullptr;
    REQUIRE_MESSAGE(sm3::tbl_load_open(t, l) == 0, sm1::errmsg());
    for (int i = 0; i < 100; i++) {
      row_t r(9000 + i, "own");
      uint64_t own = 0;
      REQUIRE(sm3::tbl_load_add(l, r.d, r.null, own) == 0);
    }
    REQUIRE_MESSAGE(sm3::tbl_load_close(l) == 0, sm1::errmsg());
    // 6. The rest of the scan.
    int rc;
    while ((rc = sm3::tbl_scannxt(scan, id, tuple)) == 0) {
      ids.insert(id);
      rows++;
    }
    CHECK_MESSAGE(rc == 1, sm1::errmsg());
    sm3::tbl_scanend(scan);
    sm3::tbl_close(t);
    REQUIRE_MESSAGE(sm3::commit(ss2) == 0, sm1::errmsg());
    CHECK(rows == 1500);
    CHECK(ids.size() == 1500);
    // 7. A new scan.
    db.begin();
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
    REQUIRE(sm3::tbl_scan_columns(t, {}, {}, 0, UINT64_MAX, scan) == 0);
    rows = 0;
    while (sm3::tbl_scannxt(scan, id, tuple) == 0) {
      rows++;
    }
    sm3::tbl_scanend(scan);
    sm3::tbl_close(t);
    db.commit();
    CHECK(rows == 1500 - 3 + 200);
    sm3::session_close(ss2);
  }
}

// Verify that a row cursor gives each column of a row, and null for a
// column not read, whatever the row groups hold: the reader visits only
// the columns present (ISSUE.md 2.39).
// 1. Load a row group of (a, b), b null in every third row. Add z
//    (int8, missing -7) and y (float8, no missing value). Load another.
// 2. Delete a row of the first.
// 3. Read each choice of the four columns, and check each row: z is -7
//    and y is null in the first row group, both have their own values in
//    the second, and a column not chosen is null.
TEST_CASE("a row cursor of some columns over columns added since") {
  constexpr int r = 100;
  col_db_t db(r);
  db.begin();
  const uint64_t c = make(db, "c", true);
  db.commit();
  // The rows from + 0 .. from + r - 1: of two columns, or of four.
  auto load = [&](int from, size_t ncols) {
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    sm3::loader_t *l = nullptr;
    REQUIRE(sm3::tbl_load_open(t, l) == 0);
    for (int a = from; a < from + r; a++) {
      const std::string b = sm2::make_varlena("n" + std::to_string(a));
      const sm2::datum_t d[4] = {
          sm2::datum_from_int32(a), reinterpret_cast<sm2::datum_t>(b.data()),
          sm2::datum_from_int64(a * 10), sm2::datum_from_double(a / 2.0)};
      const bool null[4] = {false, a % 3 == 0, a % 5 == 0, a % 7 == 0};
      uint64_t id = 0;
      REQUIRE(sm3::tbl_load_add(l, std::span(d, ncols), std::span(null, ncols),
                                id) == 0);
    }
    REQUIRE(sm3::tbl_load_close(l) == 0);
    sm3::tbl_close(t);
    db.commit();
  };
  // 1. The row groups.
  load(0, 2);
  const int64_t v = -7;
  const std::string missing(reinterpret_cast<const char *>(&v), sizeof(v));
  db.begin();
  REQUIRE(sm3::add_column(db.ss, c, {"z", sm2::type_int8.code, -1, false},
                          std::string_view(missing)) == 0);
  REQUIRE(sm3::add_column(db.ss, c, {"y", sm2::type_float8.code, -1, false},
                          std::nullopt) == 0);
  db.commit();
  load(r, 4);
  REQUIRE(row_groups(db, c) == 2);
  // 2. A row deleted.
  delete_rows(db, c, 41, 42);
  // 3. Each choice of columns.
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IS, t) == 0);
  for (int mask = 1; mask < 16; mask++) {
    CAPTURE(mask);
    std::vector<uint8_t> cols(4);
    for (int k = 0; k < 4; k++) {
      cols[k] = mask >> k & 1;
    }
    sm3::scan_t *scan = nullptr;
    REQUIRE(sm3::tbl_scan_columns(t, cols, {}, 0, UINT64_MAX, scan) == 0);
    uint64_t id;
    sm3::pin_ref_t ref;
    int a = 0, bad = 0, rc;
    while ((rc = sm3::tbl_scannxt(scan, id, ref)) == 0) {
      a += a == 41; // deleted
      sm2::datum_t d[4];
      bool null[4];
      REQUIRE(sm3::pin_deform(ref, 0, 4, d, null) == 0);
      const bool old = a < r;
      const bool want[4] = {cols[0] != 0, cols[1] && a % 3 != 0,
                            cols[2] && (old || a % 5 != 0),
                            cols[3] && !old && a % 7 != 0};
      bool ok = true;
      for (int k = 0; k < 4; k++) {
        ok = ok && null[k] == !want[k];
      }
      std::string_view b;
      ok = ok && (!want[0] || sm2::datum_to_int32(d[0]) == a) &&
           (!want[1] || (sm2::datum_bytes(&sm2::type_text, -1, d[1], b) == 0 &&
                         sm2::varlena_payload(b) == "n" + std::to_string(a))) &&
           (!want[2] || sm2::datum_to_int64(d[2]) == (old ? -7 : a * 10)) &&
           (!want[3] || sm2::datum_to_double(d[3]) == a / 2.0);
      bad += !ok;
      a++;
    }
    CHECK(rc == 1);
    CHECK(a == 2 * r);
    CHECK(bad == 0);
    sm3::tbl_scanend(scan);
  }
  sm3::tbl_close(t);
  db.commit();
}

// Verify that the sealer cleans up many old versions in few transactions
// once the snapshot that sees them ends (ISSUE.md 2.38).
// 1. Load 100 row groups of 5 rows into each of x and y, delete a row of
//    each, and compact them all while an older snapshot is open.
// 2. Attach a sealer: its first pass finds the versions. While the
//    snapshot is open, every deletes entry stays.
// 3. End the snapshot: every entry goes. The timestamps move by one for
//    each erase and two for each commit: by the versions and a few more,
//    and not by three for each version.
TEST_CASE("the sealer cleans up many old versions in few transactions") {
  constexpr int rgs = 100, r = 5;
  col_db_t db(r);
  db.begin();
  const uint64_t oids[2] = {make(db, "x", true), make(db, "y", true)};
  db.commit();
  sm3::session_t *old = nullptr;
  REQUIRE(sm3::session_open(db.cat, db.open(), old) == 0);
  // 1. The versions.
  std::vector<std::pair<uint64_t, rgv_t>> vers;
  for (const uint64_t c : oids) {
    load_rows(db, c, rgs * r);
    db.begin();
    sm3::table_t *t = nullptr;
    REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
    sm3::scan_t *scan = nullptr;
    REQUIRE(sm3::tbl_scan_rows(t, scan) == 0);
    std::vector<std::pair<sm3::place_t, uint64_t>> rows;
    uint64_t id;
    std::string_view tuple;
    for (int i = 0; sm3::tbl_scannxt(scan, id, tuple) == 0; i++) {
      if (i % r == 0) {
        rows.push_back({sm3::tbl_scan_place(scan), id});
      }
    }
    sm3::tbl_scanend(scan);
    REQUIRE(rows.size() == size_t(rgs));
    for (const auto &[place, row_id] : rows) {
      REQUIRE(sm3::tbl_delete_at(t, place, row_id) == 0);
      vers.push_back({c, rgv(place)});
    }
    sm3::tbl_close(t);
    db.commit();
  }
  REQUIRE(sm3::begin(old, sm1::xctlevel_t::repeatable_read) == 0);
  REQUIRE(count_in(old, oids[0]) == size_t(rgs * (r - 1)));
  for (const auto &[c, rv] : vers) {
    REQUIRE(compact(db.ss, c, rv));
  }
  // The versions with an entry left.
  auto left = [&] {
    size_t n = 0;
    for (const auto &[c, rv] : vers) {
      n += deletes_of(db, c, rv) != 0;
    }
    return n;
  };
  // 2. The sealer, with two passes or more over the cleanups.
  attach_sealer(db);
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));
  CHECK(left() == vers.size());
  // 3. The snapshot's end.
  const uint64_t before = sm1::gc_watermark(db.s);
  REQUIRE(sm3::commit(old) == 0);
  const uint64_t from = sm1::gc_watermark(db.s);
  CHECK(from > before);
  CHECK(soon([&] { return left() == 0; }));
  CHECK(sm1::gc_watermark(db.s) - from < vers.size() + 40);
  sm3::sealer_detach(db.cat);
  sm3::session_close(old);
}

namespace {

/* The versions of c's row groups, read with no scan of their rows. */
std::vector<rgv_t> versions(col_db_t &db, uint64_t c) {
  db.begin();
  std::vector<rgv_t> out = rgs_in(db.ss, c);
  db.commit();
  return out;
}

} // namespace

// Verify a commit queues the compaction of a row group at a fifth of its own
// rows, where its bytes closed it with few (ISSUE.md 2.9).
// 1. Row groups full at 50 rows' bytes. Attach a sealer, and insert 50 rows
//    of 1,000 bytes: one row group of 50 rows.
// 2. Delete 6 rows, and 4 more at a savepoint that is rolled back: 6 are not
//    a fifth, and its version stays.
// 3. Detach the sealer, and attach it again, as a restart does. Delete 3
//    more in one commit, and the 10th in another: the version changes with
//    no scan after that commit, as the commit counts what others deleted.
// 4. The version has 40 rows: 7 more deleted are not a fifth; 8 are.
TEST_CASE("a commit compacts a row group of wide rows a fifth dead") {
  col_db_t db;
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 50 * wide_bytes(1000)) == 0);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1.
  attach_sealer(db);
  insert_wide(db, c, 0, 50, 1000);
  sm3::sealer_wait_idle(db.cat);
  const std::vector<rgv_t> v0 = versions(db, c);
  REQUIRE(v0.size() == 1);
  REQUIRE(v0[0].ver == 0);
  REQUIRE(rg_rows(db, c) == 50);
  // 2.
  std::vector<std::pair<sm3::place_t, uint64_t>> at;
  for (int a = 0; a < 10; a++) {
    at.push_back(where(db, c, a));
  }
  db.begin();
  sm3::table_t *t = nullptr;
  REQUIRE(sm3::tbl_open(db.ss, c, sm1::SM_LOCKMODE_IX, t) == 0);
  for (int a = 0; a < 6; a++) {
    REQUIRE(sm3::tbl_delete_at(t, at[a].first, at[a].second) == 0);
  }
  const int mark = sm3::savepoint(db.ss);
  for (int a = 6; a < 10; a++) {
    REQUIRE(sm3::tbl_delete_at(t, at[a].first, at[a].second) == 0);
  }
  REQUIRE(sm3::rollback(db.ss, mark) == 0);
  sm3::tbl_close(t);
  db.commit();
  sm3::sealer_wait_idle(db.cat);
  CHECK(versions(db, c) == v0);
  // 3.
  sm3::sealer_detach(db.cat);
  attach_sealer(db);
  delete_rows(db, c, 6, 9);
  sm3::sealer_wait_idle(db.cat);
  CHECK(versions(db, c) == v0);
  delete_rows(db, c, 9, 10);
  sm3::sealer_wait_idle(db.cat);
  const std::vector<rgv_t> v1 = versions(db, c);
  REQUIRE(v1.size() == 1);
  CHECK(v1[0].rg_id == v0[0].rg_id);
  CHECK(v1[0].ver == 1);
  CHECK(rg_rows(db, c) == 40);
  // 4.
  delete_rows(db, c, 10, 17);
  sm3::sealer_wait_idle(db.cat);
  CHECK(versions(db, c) == v1);
  delete_rows(db, c, 17, 18);
  sm3::sealer_wait_idle(db.cat);
  const std::vector<rgv_t> v2 = versions(db, c);
  REQUIRE(v2.size() == 1);
  CHECK(v2[0].ver == 2);
  CHECK(rg_rows(db, c) == 32);
  CHECK(scan_rows(db, c).size() == 32);
  sm3::sealer_detach(db.cat);
}

// Verify a commit that deletes the only row of a row group, as a very wide
// row has, leaves a table that reads and writes well (ISSUE.md 2.9).
// 1. Row groups full at 1 byte. Attach a sealer, and insert 3 rows: three
//    row groups of one row each.
// 2. Delete the row of one: its version goes, and two rows are read.
// 3. Delete the others: none is read. A row inserted then is read.
TEST_CASE("a commit that deletes a row group's only row compacts it") {
  col_db_t db;
  REQUIRE(sm3::cat_set_rg_bytes(db.cat, 1) == 0);
  db.begin();
  uint64_t c = make(db, "c", true);
  db.commit();
  // 1.
  attach_sealer(db);
  insert_wide(db, c, 0, 3, 100);
  sm3::sealer_wait_idle(db.cat);
  const std::vector<rgv_t> v0 = versions(db, c);
  REQUIRE(v0.size() == 3);
  // 2.
  const rgv_t one = rgv(where(db, c, 1).first);
  delete_rows(db, c, 1, 2);
  sm3::sealer_wait_idle(db.cat);
  for (const rgv_t &v : versions(db, c)) {
    CHECK(v != one);
  }
  CHECK(scan_rows(db, c).size() == 2);
  // 3.
  delete_rows(db, c, 0, 1);
  delete_rows(db, c, 2, 3);
  sm3::sealer_wait_idle(db.cat);
  CHECK(scan_rows(db, c).empty());
  insert_wide(db, c, 3, 4, 100);
  sm3::sealer_wait_idle(db.cat);
  CHECK(scan_rows(db, c).size() == 1);
  sm3::sealer_detach(db.cat);
}

// Verify the sealer keeps nothing of a dropped table, and that nothing that
// comes late for one brings it back (ISSUE.md 2.9).
// 1. Attach a sealer. Insert into 20 column store tables, and seal one: it
//    keeps counts of 20.
// 2. Insert into a temporary table: still 20, as it never seals one.
// 3. Drop a table and roll back: 20. Drop 19, and commit: 1.
// 4. Give it a late commit's count of a dropped table, and a late job of
//    its seal: 1.
// 5. The table left still counts: a full row group's rows are sealed.
TEST_CASE("the sealer forgets a dropped table") {
  col_db_t db(100);
  std::vector<uint64_t> oids;
  db.begin();
  for (int i = 0; i < 20; i++) {
    oids.push_back(make(db, ("c" + std::to_string(i)).c_str(), true));
  }
  db.commit();
  // 1.
  attach_sealer(db);
  CHECK(sm3::sealer_tables(db.cat) == 0);
  for (uint64_t c : oids) {
    insert_rows(db, c, 0, c == oids[0] ? 100 : 60);
  }
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, oids[0]) == 1);
  CHECK(sm3::sealer_tables(db.cat) == 20);
  // 2.
  db.begin();
  uint64_t temp = 0;
  const std::vector<sm3::column_spec_t> cols = {
      {"a", sm2::type_int4.code, -1, true},
      {"b", sm2::type_text.code, -1, false}};
  REQUIRE(sm3::create_temp_table(db.ss, "t", cols, temp,
                                 {.column_store = true}) == 0);
  db.commit();
  insert_rows(db, temp, 0, 60);
  delete_rows(db, temp, 0, 30);
  CHECK(sm3::sealer_tables(db.cat) == 20);
  // 3.
  db.begin();
  REQUIRE(sm3::drop_table(db.ss, oids[0]) == 0);
  REQUIRE(sm3::abort(db.ss) == 0);
  CHECK(sm3::sealer_tables(db.cat) == 20);
  db.begin();
  for (int i = 0; i < 19; i++) {
    REQUIRE(sm3::drop_table(db.ss, oids[i]) == 0);
  }
  db.commit();
  CHECK(sm3::sealer_tables(db.cat) == 1);
  // 4.
  sm3::sealer_count(db.cat, oids[0], {1, 10, 10}, 0);
  sm3::sealer_enqueue(db.cat, oids[1]);
  sm3::sealer_wait_idle(db.cat);
  CHECK(sm3::sealer_tables(db.cat) == 1);
  // 5.
  insert_rows(db, oids[19], 60, 100);
  sm3::sealer_wait_idle(db.cat);
  CHECK(row_groups(db, oids[19]) == 1);
  sm3::sealer_detach(db.cat);
}
