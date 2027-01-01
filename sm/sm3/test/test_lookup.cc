/*
 * Copyright (c) 2027 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_lookup.cc -- the lookups of one namespace, foreign key or table
 * by the maps the catalog keeps for them (../CATALOG.md §4.2), against
 * a model of what each session is to see.
 */

#include "db.h"
#include "doctest.h"
#include "sm3.h"

#include <map>
#include <random>
#include <string>
#include <vector>

namespace {

/* A loaded catalog with two sessions, a and b. */
class two_t : public db_t {
public:
  /* Initialize and load the catalog; open a and b over it. */
  two_t() {
    REQUIRE(sm3::cat_init(env(), "db") == 0);
    load();
  }

  /* Close both sessions and the catalog. */
  ~two_t() { unload(); }

  /* Restart, then load the catalog and open both sessions again. */
  void reload() {
    unload();
    restart();
    load();
  }

  sm3::catalog_t *cat = nullptr;
  sm3::session_t *a = nullptr, *b = nullptr;

private:
  /* Load the catalog and open a and b over it. */
  void load() {
    REQUIRE(sm3::cat_open(env(), "db", cat) == 0);
    REQUIRE(sm3::session_open(cat, open(), a) == 0);
    REQUIRE(sm3::session_open(cat, open(), b) == 0);
  }

  /* Close both sessions and the catalog. */
  void unload() {
    sm3::session_close(a);
    sm3::session_close(b);
    sm3::cat_close(cat);
  }
};

/* Begin a READ COMMITTED transaction on s. */
void begin(sm3::session_t *s) {
  REQUIRE(sm3::begin(s, sm1::xctlevel_t::read_committed) == 0);
}

/* Commit s's transaction. */
void commit_ok(sm3::session_t *s) {
  REQUIRE_MESSAGE(sm3::commit(s) == 0, sm1::errmsg());
}

/* The namespaces a session is to see, name to oid. */
using model_t = std::map<std::string, uint64_t>;

/*
 * How many lookups through s, by each of the names and by each oid ever
 * made, differ from what want has.
 */
int differ(sm3::session_t *s, const model_t &want,
           const std::vector<std::string> &names,
           const std::map<uint64_t, std::string> &made) {
  int n = 0;
  for (const std::string &name : names) {
    uint64_t oid = 0;
    bool found = sm3::cat_get_namespace(s, name, oid);
    auto it = want.find(name);
    n += found != (it != want.end()) || (found && oid != it->second);
  }
  for (const auto &[oid, name] : made) {
    std::string got;
    bool found = sm3::cat_get_namespace_name(s, oid, got);
    auto it = want.find(name);
    bool there = it != want.end() && it->second == oid;
    n += found != there || (found && got != name);
  }
  return n;
}

} // namespace

TEST_CASE("a namespace's lookups follow pending and committed DDL") {
  // Verify the lookups by name and by oid see what a scan of every
  // namespace would.
  // 1. In 300 transactions of a, create or drop namespaces at random, with
  //    4 names, so that a name is used again and again.
  // 2. At random, set a savepoint, and roll back to it.
  // 3. After each change, a sees its model, and b the committed one.
  // 4. Commit or abort: both see the committed model. Each 100
  //    transactions, load the catalog again and compare.
  two_t db;
  std::mt19937 rnd(40);
  const std::vector<std::string> names = {"w", "x", "y", "z"};
  std::map<uint64_t, std::string> made;
  model_t committed;
  int wrong = 0;
  for (int i = 0; i < 300; i++) {
    begin(db.a);
    model_t own = committed, marked;
    int mark = 0;
    for (int k = 0; k < 8; k++) {
      const std::string &name = names[rnd() % names.size()];
      const unsigned act = rnd() % 6;
      if (act == 0 && mark == 0) {
        mark = sm3::savepoint(db.a);
        REQUIRE(mark > 0);
        marked = own;
      } else if (act == 1 && mark != 0) {
        REQUIRE(sm3::rollback(db.a, mark) == 0);
        own = marked;
      } else if (own.count(name)) {
        REQUIRE_MESSAGE(sm3::drop_namespace(db.a, own[name]) == 0,
                        sm1::errmsg());
        own.erase(name);
      } else {
        uint64_t oid = 0;
        REQUIRE_MESSAGE(sm3::create_namespace(db.a, name, oid) == 0,
                        sm1::errmsg());
        own[name] = oid;
        made[oid] = name;
      }
      wrong += differ(db.a, own, names, made);
      wrong += differ(db.b, committed, names, made);
    }
    if (rnd() % 4 == 0) {
      REQUIRE(sm3::abort(db.a) == 0);
    } else {
      commit_ok(db.a);
      committed = own;
    }
    if (i % 100 == 99) {
      db.reload();
    }
    wrong += differ(db.a, committed, names, made);
    wrong += differ(db.b, committed, names, made);
    // The ones of long ago are looked at no more, to keep this fast.
    while (made.size() > 20) {
      made.erase(made.begin());
    }
  }
  CHECK(wrong == 0);
}

TEST_CASE("a foreign key and a store find their table through its changes") {
  // Verify the lookups by a foreign key's oid and by a store, of a
  // committed table and of one a transaction has changed.
  // 1. a makes a parent and a child with a foreign key: a finds the key,
  //    b does not. After the commit, both do.
  // 2. a renames the child, truncates it and drops the key: a does not find
  //    the key, and b does. a rolls back to before the drop: a does again.
  // 3. Commit, and load the catalog again: the key and the new store find
  //    the child, and the old store finds nothing.
  // 4. Drop the child: neither the key nor the store finds it.
  two_t db;
  std::vector<sm3::column_spec_t> cols = {
      {"id", sm2::type_int4.code, -1, true}};
  uint64_t p = 0, p_id = 0, c = 0, fk = 0;
  auto finds = [&](sm3::session_t *s) {
    uint64_t table = 0;
    sm3::fkey_rec_t got;
    return sm3::cat_get_fkey(s, fk, table, got) == 0 && table == c &&
           got.oid == fk;
  };
  begin(db.a);
  REQUIRE(sm3::create_table(db.a, sm3::nsp_public, "p", cols, p) == 0);
  std::vector<sm3::index_key_spec_t> keys = {{0, false, false, std::nullopt}};
  REQUIRE(sm3::create_index(db.a, p, "p_id", keys, p_id, {.unique = true}) ==
          0);
  REQUIRE(sm3::create_table(db.a, sm3::nsp_public, "c", cols, c) == 0);
  sm3::fkey_rec_t def;
  def.name = "c_id";
  def.ref_table = p;
  def.ref_index = p_id;
  def.attnums = {0};
  def.ref_attnums = {0};
  REQUIRE_MESSAGE(sm3::create_fkey(db.a, c, def, fk) == 0, sm1::errmsg());
  CHECK(finds(db.a));
  CHECK_FALSE(finds(db.b));
  commit_ok(db.a);
  CHECK(finds(db.a));
  CHECK(finds(db.b));

  const uint64_t old_store = sm3::cat_get_table(db.cat, c)->storeid;
  begin(db.a);
  REQUIRE(sm3::rename_table(db.a, c, "c2") == 0);
  REQUIRE_MESSAGE(sm3::truncate_table(db.a, c) == 0, sm1::errmsg());
  int mark = sm3::savepoint(db.a);
  REQUIRE(mark > 0);
  REQUIRE_MESSAGE(sm3::drop_fkey(db.a, c, fk) == 0, sm1::errmsg());
  CHECK_FALSE(finds(db.a));
  CHECK(finds(db.b));
  REQUIRE(sm3::rollback(db.a, mark) == 0);
  CHECK(finds(db.a));
  commit_ok(db.a);

  for (int loads = 0; loads < 2; loads++) {
    CHECK(finds(db.a));
    CHECK(finds(db.b));
    auto now = sm3::cat_get_table(db.cat, c);
    REQUIRE(now->storeid != old_store);
    CHECK(sm3::cat_get_table_by_store(db.cat, now->storeid) == now);
    CHECK(sm3::cat_get_table_by_store(db.cat, old_store) == nullptr);
    db.reload();
  }

  const uint64_t store = sm3::cat_get_table(db.cat, c)->storeid;
  begin(db.a);
  REQUIRE_MESSAGE(sm3::drop_table(db.a, c) == 0, sm1::errmsg());
  CHECK_FALSE(finds(db.a));
  CHECK(finds(db.b));
  commit_ok(db.a);
  CHECK_FALSE(finds(db.a));
  CHECK_FALSE(finds(db.b));
  CHECK(sm3::cat_get_table_by_store(db.cat, store) == nullptr);
}
