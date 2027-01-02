/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_objects.cc -- objects' owners and ACLs in pg_global: written after
 * the database's commit, undone by a subtransaction's abort, and, when
 * the commit is to grant less, granting less in between.
 */
#include "doctest.h"

#include "home.h"
#include "sm_sys.h"
#include "sm_wrap.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <map>
#include <random>
#include <thread>

/* A table's entry: of the database 1, its oid objid, owned by owner. */
static aa_object_t table(aa_oid_t objid, aa_oid_t owner) {
  aa_object_t o;

  o.dbid = 1;
  o.objid = objid;
  o.classid = AA_CLASS_RELATION;
  o.owner = owner;
  return o;
}

/* Commit s's transaction as digres does: before and after the database's. */
static void commit(aa_session_t *s) {
  REQUIRE(0 == aa_commit(s));
  REQUIRE(0 == aa_post_commit(s));
}

// Verify that an object's entry is the session's until it commits, then
// every session's, which are told which object moved, and survives a
// restart.
// 1. In one session, set a table's owner.
// 2. Confirm that session finds it, and none other does.
// 3. Commit; confirm it is found as committed, and the other session
//    is told the table's oid moved, once.
// 4. Restart; confirm the entry reads back.
TEST_CASE("objects: set, commit, restart") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_moved_t moved;
  aa_object_t o;

  // 1.
  aa_set_object(s1, 1, table(20000, 16500));

  // 2.
  CHECK(aa_find_object({h.aa(), s1}, aa_key_t(1, 20000), o));
  CHECK(!aa_find_object({h.aa(), s2}, aa_key_t(1, 20000), o));
  CHECK(!aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), o));

  // 3.
  commit(s1);
  REQUIRE(aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), o));
  CHECK(16500 == o.owner);
  CHECK(aa_objects_moved(s2, 1, moved));
  CHECK(!moved.all);
  REQUIRE(1 == moved.oids.size());
  CHECK(20000 == moved.oids[0]);
  CHECK(!aa_objects_moved(s2, 1, moved));
  aa_session_free(s1);
  aa_session_free(s2);

  // 4.
  h.restart();
  REQUIRE(aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), o));
  CHECK(16500 == o.owner);
  CHECK(AA_CLASS_RELATION == o.classid);
}

// Verify that aa_objects_stale(), which digres asks at every lock, says
// when aa_objects_moved() has something to say, and only then.
// 1. Confirm that no session is stale before a commit, nor after another
//    session's change that is not committed.
// 2. Commit it: every session is stale, the other's too, until it asks
//    aa_objects_moved(); asking aa_objects_stale() again changes nothing.
// 3. Commit a revoke: the other is stale at aa_commit() already, before the
//    database's commit, and again after aa_post_commit().
// 4. Confirm that a role's commit, and an abort of a change that was not
//    written, make no session stale; that an abort that puts back an entry
//    does.
TEST_CASE("objects: a session is stale until it asks what moved") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_session_t *other = aa_session_new(h.aa());
  aa_object_t granted = table(20000, 16500), revoked = granted;
  aa_moved_t moved;
  aa_role_t r;

  granted.has_acl = revoked.has_acl = true;
  granted.acl = aa_acl_text({{16501, 16500, AA_SELECT}});

  // 1.
  CHECK(!aa_objects_stale(other));
  aa_set_object(s, 1, granted);
  CHECK(!aa_objects_stale(other));
  CHECK(!aa_objects_moved(other, 1, moved));

  // 2.
  commit(s);
  for (aa_session_t *each : {s, other}) {
    CHECK(aa_objects_stale(each));
    CHECK(aa_objects_stale(each));
    CHECK(aa_objects_moved(each, 1, moved));
    CHECK(!aa_objects_stale(each));
  }

  // 3.
  aa_set_object(s, 1, revoked);
  REQUIRE(0 == aa_commit(s));
  CHECK(aa_objects_stale(other));
  CHECK(aa_objects_moved(other, 1, moved));
  CHECK(!aa_objects_stale(other));
  REQUIRE(0 == aa_post_commit(s));
  CHECK(aa_objects_stale(other));
  CHECK(aa_objects_moved(other, 1, moved));

  // 4.
  r.oid = 16500;
  r.rolname = "r";
  aa_put_role(s, 1, r);
  commit(s);
  CHECK(!aa_objects_stale(other));
  aa_set_object(s, 1, granted);
  REQUIRE(0 == aa_abort(s));
  CHECK(!aa_objects_stale(other));
  aa_set_object(s, 1, table(20000, 16501));
  REQUIRE(0 == aa_commit(s));
  CHECK(aa_objects_moved(other, 1, moved));
  REQUIRE(0 == aa_abort(s));
  CHECK(aa_objects_stale(other));
  aa_session_free(s);
  aa_session_free(other);
}

// Verify that a session told which objects moved is never told too few:
// past the changes aa keeps of, it is told all of them moved.
// 1. One transaction sets the owner of 4,097 tables, one more than aa
//    keeps; confirm another session is told all moved, or every oid.
// 2. One transaction sets 2 tables' owners, and the next 4,095 more:
//    the first of the 2 is no longer kept; confirm the other session is
//    told all moved, or every oid of the 4,097.
TEST_CASE("objects: more changes than are kept say all") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_moved_t moved;

  // 1.
  for (aa_oid_t i = 0; i < 4097; i++)
    aa_set_object(s1, 1, table(20000 + i, 16500));
  commit(s1);
  REQUIRE(aa_objects_moved(s2, 1, moved));
  CHECK((moved.all || 4097 == moved.oids.size()));

  // 2.
  for (aa_oid_t i = 0; i < 2; i++)
    aa_set_object(s1, 1, table(30000 + i, 16500));
  commit(s1);
  for (aa_oid_t i = 2; i < 4097; i++)
    aa_set_object(s1, 1, table(30000 + i, 16500));
  commit(s1);
  REQUIRE(aa_objects_moved(s2, 1, moved));
  CHECK((moved.all || 4097 == moved.oids.size()));
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify that a session is told which classes of object changed, so that it
// drops only what a change can touch.
// 1. A table's entry changes: no schema and no database is reported.
// 2. A schema's entry of another database changes: nothing of a schema.
// 3. A schema's entry of this database changes: a schema is reported.
// 4. A database's entry changes, under any dbid: a database is reported.
// 5. A database is dropped: a database is reported, and no oid of 0.
// 6. More changes than are kept: both are reported, with all.
TEST_CASE("objects: a change says its class") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_moved_t moved;
  auto of_class = [](aa_oid_t objid, aa_class_t classid) {
    aa_object_t o = table(objid, 16500);
    o.classid = classid;
    return o;
  };

  // 1.
  aa_set_object(s1, 1, table(20000, 16500));
  commit(s1);
  REQUIRE(aa_objects_moved(s2, 1, moved));
  CHECK(!moved.namespaces);
  CHECK(!moved.databases);

  // 2.
  aa_object_t other = of_class(20001, AA_CLASS_NAMESPACE);
  other.dbid = 2;
  aa_set_object(s1, 1, other);
  commit(s1);
  REQUIRE(aa_objects_moved(s2, 1, moved));
  CHECK(!moved.namespaces);
  CHECK(moved.oids.empty());

  // 3.
  aa_set_object(s1, 1, of_class(20002, AA_CLASS_NAMESPACE));
  commit(s1);
  REQUIRE(aa_objects_moved(s2, 1, moved));
  CHECK(moved.namespaces);
  CHECK(!moved.databases);

  // 4.
  aa_object_t db = of_class(20003, AA_CLASS_DATABASE);
  db.dbid = 2;
  aa_set_object(s1, 1, db);
  commit(s1);
  REQUIRE(aa_objects_moved(s2, 1, moved));
  CHECK(moved.databases);
  CHECK(!moved.namespaces);

  // 5.
  aa_forget_database(s1, 1, 1);
  commit(s1);
  REQUIRE(aa_objects_moved(s2, 1, moved));
  CHECK(moved.databases);
  CHECK(moved.oids.empty());

  // 6.
  for (aa_oid_t i = 0; i < 4097; i++)
    aa_set_object(s1, 1, table(30000 + i, 16500));
  commit(s1);
  REQUIRE(aa_objects_moved(s2, 1, moved));
  CHECK((!moved.all || (moved.namespaces && moved.databases)));
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify that the commits of objects' entries are ordered, and a change's
// read waits out one in flight: what it reads is as that commit left it,
// not as it was before.
// 1. Session 1 sets a table's owner and runs aa_commit().
// 2. Session 2 asks to read entries settled: it waits.
// 3. Session 1 runs aa_post_commit(): session 2 goes on, and finds the
//    owner as session 1 left it.
// 4. Session 1's own commit does not wait on itself.
TEST_CASE("objects: a change's read waits out a commit in flight") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_object_t o;

  // 1.
  aa_set_object(s1, 1, table(20000, 16500));
  REQUIRE(0 == aa_commit(s1));

  // 2.
  std::future<void> settled = std::async(
      std::launch::async, [&] { CHECK(0 == aa_object_settled(s2)); });
  CHECK(std::future_status::timeout ==
        settled.wait_for(std::chrono::milliseconds(200)));

  // 4.
  REQUIRE(0 == aa_object_settled(s1));

  // 3.
  REQUIRE(0 == aa_post_commit(s1));
  CHECK(std::future_status::ready == settled.wait_for(std::chrono::seconds(5)));
  REQUIRE(aa_find_object({h.aa(), s2}, aa_key_t(1, 20000), o));
  CHECK(16500 == o.owner);
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify that an abort after aa's part lets go of the objects' commit
// order: nothing waits on a commit that failed.
// 1. Session 1 sets a table's owner, runs aa_commit(), then aa_abort().
// 2. Session 2's settled read goes on at once.
TEST_CASE("objects: an abort lets go of the commit order") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());

  // 1.
  aa_set_object(s1, 1, table(20000, 16500));
  REQUIRE(0 == aa_commit(s1));
  REQUIRE(0 == aa_abort(s1));

  // 2.
  std::future<void> settled = std::async(
      std::launch::async, [&] { CHECK(0 == aa_object_settled(s2)); });
  CHECK(std::future_status::ready == settled.wait_for(std::chrono::seconds(5)));
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify that an interrupt ends a wait for the objects' commit order, as
// one commit that hangs would else hang every session that changes an
// entry (../../ISSUE.md, issue 1.87).
// 1. Session 1 sets a table's owner, and runs aa_commit().
// 2. Session 2 asks to read entries settled, and waits. An interrupt ends
//    the wait with AA_ERR_INTERRUPTED.
// 3. Session 2 sets another table's owner, and its aa_commit() waits. An
//    interrupt ends it the same way, and it aborts.
// 4. Session 1 runs aa_post_commit(): its owner is there, and session 2's
//    is not.
// 5. Session 2 changes its table again, and commits: an interrupted wait
//    left the order free.
TEST_CASE("objects: an interrupt ends a wait for the commit order") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_object_t o;

  // Run wait in a thread of its own; it must not return in 200 ms. Then
  // interrupt the thread; wait must fail with AA_ERR_INTERRUPTED.
  auto interrupted = [](const std::function<int()> &wait) {
    std::promise<sm_thread_ref_t> self;
    std::future<aa_errnum_t> done = std::async(std::launch::async, [&] {
      self.set_value(sm_thread_self());
      return 0 == wait() ? AA_OK : aa_errnum();
    });
    sm_thread_ref_t waiter = self.get_future().get();
    CHECK(std::future_status::timeout ==
          done.wait_for(std::chrono::milliseconds(200)));
    sm_interrupt(waiter, 1);
    CHECK(AA_ERR_INTERRUPTED == done.get());
  };

  // 1.
  aa_set_object(s1, 1, table(20000, 16500));
  REQUIRE(0 == aa_commit(s1));

  // 2.
  interrupted([&] { return aa_object_settled(s2); });

  // 3.
  aa_set_object(s2, 1, table(20001, 16500));
  interrupted([&] { return aa_commit(s2); });
  REQUIRE(0 == aa_abort(s2));

  // 4.
  REQUIRE(0 == aa_post_commit(s1));
  CHECK(aa_find_object({h.aa(), s2}, aa_key_t(1, 20000), o));
  CHECK(!aa_find_object({h.aa(), s2}, aa_key_t(1, 20001), o));

  // 5.
  REQUIRE(0 == aa_object_settled(s2));
  aa_set_object(s2, 1, table(20001, 16500));
  REQUIRE(0 == aa_commit(s2));
  REQUIRE(0 == aa_post_commit(s2));
  CHECK(aa_find_object({h.aa(), s1}, aa_key_t(1, 20001), o));
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify that a subtransaction's abort undoes its changes alone, and its
// commit hands them to its parent.
// 1. At level 1 set a table's owner; at level 2 set another's.
// 2. Abort level 2; confirm only the first is left.
// 3. At level 2 set the second's again, commit level 2, abort level 2
//    of a new subtransaction; confirm both are left.
TEST_CASE("objects: subtransactions") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_object_t o;

  // 1.
  aa_set_object(s, 1, table(20000, 16500));
  aa_set_object(s, 2, table(20001, 16500));

  // 2.
  aa_subabort(s, 2);
  CHECK(aa_find_object({h.aa(), s}, aa_key_t(1, 20000), o));
  CHECK(!aa_find_object({h.aa(), s}, aa_key_t(1, 20001), o));

  // 3.
  aa_set_object(s, 2, table(20001, 16500));
  aa_subcommit(s, 2);
  aa_subabort(s, 2);
  CHECK(aa_find_object({h.aa(), s}, aa_key_t(1, 20000), o));
  CHECK(aa_find_object({h.aa(), s}, aa_key_t(1, 20001), o));
  aa_session_free(s);
}

// Verify that a crash between pg_global's commit and the database's
// leaves an object granting less, never more: its owner the superuser,
// its ACL what both the old and the new grant.
// 1. Commit a table owned by role A, granting role B SELECT and UPDATE.
// 2. Change its owner to C and its ACL to B SELECT and INSERT; run the
//    commit before the database's, then crash.
// 3. Restart; confirm the owner is the superuser, and B has SELECT alone.
TEST_CASE("objects: a crash between the commits grants less") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_object_t o = table(20000, 16500);
  aa_acl_item_t mine = {16500, 16500, AA_ALL_RIGHTS_RELATION};

  // 1.
  o.has_acl = true;
  o.acl = aa_acl_text({mine, {16501, 16500, AA_SELECT | AA_UPDATE}});
  aa_set_object(s, 1, o);
  commit(s);

  // 2.
  o.owner = 16502;
  o.acl = aa_acl_text({mine, {16501, 16500, AA_SELECT | AA_INSERT}});
  aa_set_object(s, 1, o);
  REQUIRE(0 == aa_commit(s));
  aa_session_free(s);

  // 3.
  h.restart();
  REQUIRE(aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), o));
  CHECK(AA_BOOTSTRAP_SUPERUSER == o.owner);
  auto items = aa_acl_items(o.acl);
  REQUIRE(2 == items.size());
  CHECK(16500 == items[0].grantee);
  CHECK(16501 == items[1].grantee);
  CHECK(AA_SELECT == items[1].privs);
}

/* Database 1's entry with no PUBLIC privilege: the superuser's alone. */
static aa_object_t database_revoked(void) {
  aa_object_t db;

  db.dbid = 1;
  db.objid = 0;
  db.classid = AA_CLASS_DATABASE;
  db.owner = AA_BOOTSTRAP_SUPERUSER;
  db.has_acl = true;
  db.acl = aa_acl_text({{AA_BOOTSTRAP_SUPERUSER, AA_BOOTSTRAP_SUPERUSER,
                         AA_ALL_RIGHTS_DATABASE}});
  return db;
}

// Verify that a crash between the commits grants less of an object that
// has no entry, as of one that has: a database's default, which lets
// PUBLIC connect, is no entry at all.
// 1. Revoke CONNECT from PUBLIC on database 1, which has no entry, and
//    commit aa's part only.
// 2. Restart, as a crash before aa_post_commit() leaves it.
// 3. Confirm a role that is no superuser may not connect.
TEST_CASE("objects: a crash between the commits grants less of no entry") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_object_t o;
  const char *why;

  // 1.
  REQUIRE(!aa_find_object({h.aa(), NULL}, aa_key_t(1, 0), o));
  REQUIRE(aa_connect_okay({h.aa(), NULL, 1}, 16501, why));
  aa_set_object(s, 1, database_revoked());
  REQUIRE(0 == aa_commit(s));
  aa_session_free(s);

  // 2.
  h.restart();

  // 3.
  CHECK(!aa_connect_okay({h.aa(), NULL, 1}, 16501, why));
}

// Verify that an abort after aa's part puts an object that had no entry
// back as having none.
// 1. Revoke CONNECT from PUBLIC on database 1, which has no entry, and
//    commit aa's part only.
// 2. Abort, as a failed database commit does.
// 3. Confirm the database has no entry, and a role may connect.
TEST_CASE("objects: an abort puts back no entry") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_object_t o;
  const char *why;

  // 1.
  aa_set_object(s, 1, database_revoked());
  REQUIRE(0 == aa_commit(s));

  // 2.
  REQUIRE(0 == aa_abort(s));
  aa_session_free(s);

  // 3.
  CHECK(!aa_find_object({h.aa(), NULL}, aa_key_t(1, 0), o));
  CHECK(aa_connect_okay({h.aa(), NULL, 1}, 16501, why));
  h.restart();
  CHECK(!aa_find_object({h.aa(), NULL}, aa_key_t(1, 0), o));
}

// Verify that the database's commit failing puts back what aa_commit()
// wrote before it.
// 1. Commit a table owned by role A.
// 2. Change its owner to B; run the commit before the database's.
// 3. Abort, as a failed database commit does.
// 4. Restart; confirm A owns it.
TEST_CASE("objects: abort puts back") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_object_t o;

  // 1.
  aa_set_object(s, 1, table(20000, 16500));
  commit(s);

  // 2.
  aa_set_object(s, 1, table(20000, 16501));
  REQUIRE(0 == aa_commit(s));

  // 3.
  REQUIRE(0 == aa_abort(s));
  aa_session_free(s);

  // 4.
  h.restart();
  REQUIRE(aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), o));
  CHECK(16500 == o.owner);
}

// Verify that an object dropped, and a database dropped, lose their
// entries after the commit, and other databases' stay.
// 1. Commit three tables: two of database 1, one of database 2.
// 2. Forget one of database 1's, and database 2.
// 3. Commit; confirm only database 1's other table is left.
// 4. Restart; confirm the same.
TEST_CASE("objects: forget") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_object_t o = table(20002, 16500);

  // 1.
  o.dbid = 2;
  aa_set_object(s, 1, table(20000, 16500));
  aa_set_object(s, 1, table(20001, 16500));
  aa_set_object(s, 1, o);
  commit(s);

  // 2.
  aa_forget_object(s, 1, aa_key_t(1, 20000));
  aa_forget_database(s, 1, 2);

  // 3.
  commit(s);
  aa_session_free(s);
  CHECK(1 == aa_objects(h.aa())->size());

  // 4.
  h.restart();
  CHECK(1 == aa_objects(h.aa())->size());
  CHECK(aa_find_object({h.aa(), NULL}, aa_key_t(1, 20001), o));
}

/* Whether the state all has the entries of want, and no other, by each of
 * its reads. */
static bool same_entries(const aa_objects_t &all,
                         const std::map<aa_key_t, aa_object_t> &want) {
  auto same = [](const aa_object_t &a, const aa_object_t &b) {
    return a.dbid == b.dbid && a.objid == b.objid && a.owner == b.owner &&
           a.has_acl == b.has_acl && a.acl == b.acl;
  };
  std::map<uint64_t, std::vector<aa_key_t>> keys;
  auto next = want.begin();
  bool ok = all.size() == want.size();

  all.each([&](const aa_object_t &o) {
    ok = ok && want.end() != next && same(next->second, o);
    if (want.end() != next)
      ++next;
  });
  for (const auto &[key, o] : want) {
    const aa_object_t *found = all.find(key);
    ok = ok && NULL != found && same(*found, o);
    keys[key.first].push_back(key);
  }
  for (uint64_t dbid = 0; dbid < 6; dbid++)
    ok = ok && all.keys_of(dbid) == keys[dbid];
  return ok;
}

// Verify that a state changed page by page has the entries a plain map has,
// and that a copy of it made before a change stays as it was.
// 1. Keep a state and a map, both empty.
// 2. Make random changes to both, many or few, next to each other or far
//    apart: new entries, entries replaced, and entries gone, some of which
//    there never were. At times drop a database.
// 3. Confirm after each that the two agree, and that keys with no entry are
//    not found. Keep a copy of both now and then.
// 4. Confirm that every copy is still as it was.
TEST_CASE("objects: pages against a map") {
  std::mt19937 rng(231);
  // 1.
  aa_objects_t all;
  std::map<aa_key_t, aa_object_t> want;
  std::vector<std::pair<aa_objects_t, std::map<aa_key_t, aa_object_t>>> kept;
  int wrong = 0;

  for (int round = 0; round < 600; round++) {
    // 2.
    const uint32_t span = rng() % 2 ? 300 : 5000;
    const uint32_t n = 0 == rng() % 10 ? 800 : 1 + rng() % 5;
    const aa_oid_t from = rng() % 3 * 255;
    std::map<aa_key_t, aa_object_t> objects;
    aa_entry_changes_t changes;
    for (uint32_t i = 0; i < n; i++) {
      aa_object_t o = table(from + rng() % span, rng());
      o.dbid = 1 + rng() % 4;
      o.has_acl = rng() % 2;
      if (o.has_acl)
        o.acl = std::string(rng() % 40, 'a');
      aa_key_t key(o.dbid, o.objid);
      objects[key] = o;
      changes[key] = rng() % 5 < 2 ? NULL : &objects[key];
    }
    all.apply(changes);
    for (const auto &[key, o] : changes)
      if (NULL != o)
        want[key] = *o;
      else
        want.erase(key);
    if (0 == rng() % 50) {
      uint64_t dbid = 1 + rng() % 5;
      all.drop_database(dbid);
      want.erase(want.lower_bound(aa_key_t(dbid, 0)),
                 want.lower_bound(aa_key_t(dbid + 1, 0)));
    }

    // 3.
    wrong += !same_entries(all, want);
    for (int i = 0; i < 20; i++) {
      aa_key_t key(rng() % 6, rng() % 6000);
      wrong += (NULL != all.find(key)) != (0 != want.count(key));
    }
    if (0 == round % 20)
      kept.emplace_back(all, want);
  }
  CHECK(0 == wrong);

  // 4.
  for (const auto &[state, entries] : kept)
    CHECK(same_entries(state, entries));
}

// Verify that a commit copies the entries near the one it changes, and
// shares the others with the state before, however many they are.
// 1. Commit 3,000 tables of one database, and one of another.
// 2. In a commit, change one table's owner.
// 3. Confirm that the new state has the change and the old one has not.
// 4. Confirm that at most 256 entries have moved in memory.
// 5. Do the same for a commit that takes a privilege away, which replaces
//    the state twice.
TEST_CASE("objects: a commit shares what it does not change") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_object_t other = table(20000, 16500);
  auto moved = [](const aa_objects_t &a, const aa_objects_t &b) {
    int n = 0;
    a.each([&](const aa_object_t &o) {
      n += &o != b.find(aa_key_t(o.dbid, o.objid));
    });
    return n;
  };

  // 1.
  for (aa_oid_t i = 0; i < 3000; i++)
    aa_set_object(s, 1, table(20000 + i, 16500));
  other.dbid = 2;
  aa_set_object(s, 1, other);
  commit(s);
  auto before = aa_objects(h.aa());
  REQUIRE(3001 == before->size());

  // 2.
  aa_object_t o = table(21000, 16501);
  o.has_acl = true;
  o.acl = aa_acl_text({{16501, 16501, AA_SELECT | AA_UPDATE}});
  aa_set_object(s, 1, o);
  commit(s);

  // 3.
  auto after = aa_objects(h.aa());
  CHECK(16500 == before->find(aa_key_t(1, 21000))->owner);
  CHECK(16501 == after->find(aa_key_t(1, 21000))->owner);
  CHECK(3001 == after->size());

  // 4.
  CHECK(1 <= moved(*before, *after));
  CHECK(256 >= moved(*before, *after));

  // 5.
  o.acl = aa_acl_text({{16501, 16501, AA_SELECT}});
  aa_set_object(s, 1, o);
  commit(s);
  auto last = aa_objects(h.aa());
  CHECK(o.acl == last->find(aa_key_t(1, 21000))->acl);
  CHECK(256 >= moved(*after, *last));
  aa_session_free(s);
}

// Verify that a database's drop removes its entries from every page, in
// memory and on disk, and no other database's.
// 1. Commit 1,000 tables of each of three databases, and the entries of the
//    databases themselves.
// 2. Drop the second database, and confirm what is left.
// 3. Restart; confirm the same.
TEST_CASE("objects: a dropped database has many pages") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  auto check = [&] {
    auto all = aa_objects(h.aa());
    CHECK(2002 == all->size());
    CHECK(1001 == all->keys_of(1).size());
    CHECK(0 == all->keys_of(2).size());
    CHECK(1001 == all->keys_of(3).size());
    CHECK(nullptr == all->find(aa_key_t(2, 20500)));
  };

  // 1.
  for (uint64_t dbid = 1; dbid <= 3; dbid++)
    for (aa_oid_t i = 0; i <= 1000; i++) {
      aa_object_t o = table(0 == i ? 0 : 20000 + i, 16500);
      o.dbid = dbid;
      o.classid = 0 == i ? AA_CLASS_DATABASE : AA_CLASS_RELATION;
      aa_set_object(s, 1, o);
    }
  commit(s);
  REQUIRE(3003 == aa_objects(h.aa())->size());

  // 2.
  aa_forget_database(s, 1, 2);
  commit(s);
  aa_session_free(s);
  check();

  // 3.
  h.restart();
  check();
}

// Verify that a reader without a lock sees a commit's changes to entries in
// different pages all at once, while commits replace the pages.
// 1. Commit 1,000 tables of one owner.
// 2. Start three readers, which take a state again and again, and check
//    that the first, the middle and the last table have one owner, and that
//    the state has every table.
// 3. Commit 60 changes of the owner of those three tables.
// 4. Join the readers, and confirm that none saw a mix.
TEST_CASE("objects: readers while pages are replaced") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  const aa_oid_t three[] = {20000, 20500, 20999};
  std::atomic<bool> stop{false};
  std::atomic<int> bad{0};
  std::vector<std::thread> readers;

  // 1.
  for (aa_oid_t i = 0; i < 1000; i++)
    aa_set_object(s, 1, table(20000 + i, 16500));
  commit(s);

  // 2.
  for (int t = 0; t < 3; t++)
    readers.emplace_back([&] {
      while (!stop.load()) {
        auto all = aa_objects(h.aa());
        size_t n = 0;
        all->each([&](const aa_object_t &o) { n += 0 != o.owner; });
        aa_oid_t owner = all->find(aa_key_t(1, three[0]))->owner;
        for (aa_oid_t oid : three)
          if (1000 != n || owner != all->find(aa_key_t(1, oid))->owner)
            bad++;
      }
    });

  // 3.
  for (int i = 1; i <= 60; i++) {
    for (aa_oid_t oid : three)
      aa_set_object(s, 1, table(oid, 16500 + i));
    // aa_commit() takes the owner away first, of all three at once.
    commit(s);
  }

  // 4.
  stop = true;
  for (std::thread &t : readers)
    t.join();
  aa_session_free(s);
  CHECK(0 == bad.load());
}

// Verify that a commit based on an entry another commit has changed since
// fails, so a change never restores a right a committed one revoked.
// 1. Commit a table granting role B SELECT and UPDATE.
// 2. Both sessions read the entry, settled; session 1 revokes B's
//    SELECT, session 2 grants role C UPDATE from the old entry.
// 3. Session 1 commits; session 2's commit fails with AA_ERR_CONFLICT.
// 4. Abort session 2; confirm B has UPDATE alone and C nothing.
// 5. Session 2 reads the entry again, settled, and its change commits.
TEST_CASE("objects: a commit on a stale entry conflicts") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_object_t o = table(20000, 16500);
  aa_acl_item_t mine = {16500, 16500, AA_ALL_RIGHTS_RELATION};
  aa_object_t old, now;

  // 1.
  o.has_acl = true;
  o.acl = aa_acl_text({mine, {16501, 16500, AA_SELECT | AA_UPDATE}});
  aa_set_object(s1, 1, o);
  commit(s1);

  // 2.
  REQUIRE(0 == aa_object_settled(s1));
  REQUIRE(0 == aa_object_settled(s2));
  REQUIRE(aa_find_object({h.aa(), s1}, aa_key_t(1, 20000), o));
  REQUIRE(aa_find_object({h.aa(), s2}, aa_key_t(1, 20000), old));
  o.acl = aa_acl_text({mine, {16501, 16500, AA_UPDATE}});
  aa_set_object(s1, 1, o);
  old.acl = aa_acl_text(
      {mine, {16501, 16500, AA_SELECT | AA_UPDATE}, {16502, 16500, AA_UPDATE}});
  aa_set_object(s2, 1, old);

  // 3.
  commit(s1);
  CHECK(-1 == aa_commit(s2));
  CHECK(AA_ERR_CONFLICT == aa_errnum());

  // 4.
  CHECK(0 == aa_abort(s2));
  REQUIRE(aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), now));
  auto items = aa_acl_items(now.acl);
  REQUIRE(2 == items.size());
  CHECK(16501 == items[1].grantee);
  CHECK(AA_UPDATE == items[1].privs);

  // 5.
  REQUIRE(0 == aa_object_settled(s2));
  REQUIRE(aa_find_object({h.aa(), s2}, aa_key_t(1, 20000), old));
  old.acl =
      aa_acl_text({mine, {16501, 16500, AA_UPDATE}, {16502, 16500, AA_UPDATE}});
  aa_set_object(s2, 1, old);
  commit(s2);
  REQUIRE(aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), now));
  CHECK(3 == aa_acl_items(now.acl).size());
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify an ACL change retains its read epoch across a nested owner read.
// 1. Read a database ACL.
// 2. Revoke CONNECT in another session.
// 3. Commit that session.
// 4. Record the saved ACL before the nested owner setter settles again.
// 5. Set the owner.
// 6. Require a conflict at commit.
// 7. Confirm the owner and CONNECT stay unchanged after abort.
TEST_CASE("objects: a saved ACL keeps its epoch across an owner settle") {
  home_t h;
  aa_session_t *a = aa_session_new(h.aa());
  aa_session_t *b = aa_session_new(h.aa());
  aa_object_t object = database_revoked();
  object.has_acl = true;
  object.acl = aa_acl_text({{AA_PUBLIC, object.owner, AA_CONNECT}});
  aa_set_object(a, 1, object);
  commit(a);

  REQUIRE(0 == aa_object_settled(a));
  aa_object_t saved;
  REQUIRE(aa_find_object({h.aa(), a}, aa_key_t(1, 0), saved));
  REQUIRE(0 == aa_object_settled(b));
  aa_object_t revoked = saved;
  revoked.acl.clear();
  aa_set_object(b, 1, revoked);
  commit(b);

  // The ACL setter records the original read before the owner setter.
  saved.acl = aa_acl_text({{AA_PUBLIC, 16501, AA_CONNECT}});
  aa_set_object(a, 1, saved);
  REQUIRE(0 == aa_object_settled(a));
  REQUIRE(aa_find_object({h.aa(), a}, aa_key_t(1, 0), object));
  object.owner = 16501;
  aa_set_object(a, 1, object);
  CHECK(-1 == aa_commit(a));
  CHECK(AA_ERR_CONFLICT == aa_errnum());
  REQUIRE(0 == aa_abort(a));
  REQUIRE(aa_find_object({h.aa(), nullptr}, aa_key_t(1, 0), object));
  CHECK(object.acl.empty());
  CHECK(AA_BOOTSTRAP_SUPERUSER == object.owner);
  aa_session_free(a);
  aa_session_free(b);
}

// Verify that overlapping transactions that change different entries both
// commit.
// 1. Both sessions read settled; each sets a different table's owner.
// 2. Both commit.
TEST_CASE("objects: overlapping changes of different entries commit") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());

  // 1.
  REQUIRE(0 == aa_object_settled(s1));
  REQUIRE(0 == aa_object_settled(s2));
  aa_set_object(s1, 1, table(20000, 16500));
  aa_set_object(s2, 1, table(20001, 16500));

  // 2.
  commit(s1);
  commit(s2);
  CHECK(2 == aa_objects(h.aa())->size());
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify that an entry's changes trimmed off the kept log still fail a
// commit on an older entry: what was lost is taken as a change.
// 1. Session 2 reads settled and sets a table's owner.
// 2. Session 1 commits more changes than the log keeps.
// 3. Session 2's commit fails with AA_ERR_CONFLICT.
TEST_CASE("objects: a commit older than the kept changes conflicts") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());

  // 1.
  REQUIRE(0 == aa_object_settled(s2));
  aa_set_object(s2, 1, table(19999, 16500));

  // 2.
  for (int i = 0; i < 5000; i++)
    aa_set_object(s1, 1, table(20000 + i, 16500));
  commit(s1);

  // 3.
  CHECK(-1 == aa_commit(s2));
  CHECK(AA_ERR_CONFLICT == aa_errnum());
  CHECK(0 == aa_abort(s2));
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify that a failed final write leaves the live privileges as the
// disk has them: what the first commit wrote, granting only what the old
// and the new entry both grant.
// 1. Commit a table owned by A granting B SELECT and UPDATE; warm a
//    reader's cache of B's mask.
// 2. Change its owner to C and its ACL to B SELECT alone; run aa_commit().
// 3. Fail the final write: aa_post_commit() returns -1.
// 4. Confirm the cached reader, an uncached one and the entry say B has
//    SELECT alone and the superuser owns the table.
// 5. Restart; confirm the same from the disk.
// 6. A later commit of another entry leaves it so.
TEST_CASE("objects: a failed final write publishes what the disk has") {
  home_t h;
  aa_session_t *w = aa_session_new(h.aa());
  aa_session_t *r = aa_session_new(h.aa());
  aa_object_t o = table(20000, 16500);
  aa_acl_item_t mine = {16500, 16500, AA_ALL_RIGHTS_RELATION};
  const uint64_t both = AA_SELECT | AA_UPDATE;

  // 1.
  o.has_acl = true;
  o.acl = aa_acl_text({mine, {16501, 16500, both}});
  aa_set_object(w, 1, o);
  commit(w);
  REQUIRE(both == aa_object_mask({h.aa(), r, 1}, 20000, AA_CLASS_RELATION,
                                 16501, both));

  // 2.
  o.owner = 16502;
  o.acl = aa_acl_text({mine, {16501, 16500, AA_SELECT}});
  aa_set_object(w, 1, o);
  REQUIRE(0 == aa_commit(w));

  // 3.
  sm_wrap.fail_name = "sm_begin";
  CHECK(-1 == aa_post_commit(w));
  CHECK(sm_wrap.fail_name.empty());

  // 4.
  CHECK(AA_SELECT ==
        aa_object_mask({h.aa(), r, 1}, 20000, AA_CLASS_RELATION, 16501, both));
  CHECK(AA_SELECT == aa_object_mask({h.aa(), NULL, 1}, 20000, AA_CLASS_RELATION,
                                    16501, both));
  CHECK(AA_SELECT ==
        aa_object_mask({h.aa(), w, 1}, 20000, AA_CLASS_RELATION, 16501, both));
  REQUIRE(aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), o));
  CHECK(AA_BOOTSTRAP_SUPERUSER == o.owner);

  // 6.
  aa_set_object(w, 1, table(20001, 16500));
  commit(w);
  CHECK(AA_SELECT ==
        aa_object_mask({h.aa(), r, 1}, 20000, AA_CLASS_RELATION, 16501, both));
  aa_session_free(w);
  aa_session_free(r);

  // 5.
  h.restart();
  CHECK(AA_SELECT == aa_object_mask({h.aa(), NULL, 1}, 20000, AA_CLASS_RELATION,
                                    16501, both));
  REQUIRE(aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), o));
  CHECK(AA_BOOTSTRAP_SUPERUSER == o.owner);
}

// Verify that a failed final write of a database's revoked CONNECT, on a
// database with no entry, leaves it revoked while the server runs.
// 1. Revoke CONNECT from PUBLIC on database 1, which has no entry; run
//    aa_commit().
// 2. Fail the final write.
// 3. Confirm a role that is no superuser may not connect.
TEST_CASE("objects: a failed final write keeps a revoked connect") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  const char *why;

  // 1.
  REQUIRE(aa_connect_okay({h.aa(), NULL, 1}, 16501, why));
  aa_set_object(s, 1, database_revoked());
  REQUIRE(0 == aa_commit(s));

  // 2.
  sm_wrap.fail_name = "sm_begin";
  CHECK(-1 == aa_post_commit(s));

  // 3.
  CHECK(!aa_connect_okay({h.aa(), NULL, 1}, 16501, why));
  aa_session_free(s);
}

// Verify that the objects of a role are those it owns, and those whose
// ACL names it other than as their owner.
// 1. Set a table owned by A, granting B SELECT; another owned by B.
// 2. Ask for A's objects: A owns one and is granted none.
// 3. Ask for B's objects: B owns one and is granted one.
TEST_CASE("objects: of a role") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_object_t o = table(20000, 16500);
  std::vector<aa_object_t> owned, granted;

  // 1.
  o.has_acl = true;
  o.acl = aa_acl_text(
      {{16500, 16500, AA_ALL_RIGHTS_RELATION}, {16501, 16500, AA_SELECT}});
  aa_set_object(s, 1, o);
  aa_set_object(s, 1, table(20001, 16501));

  // 2.
  aa_objects_of({h.aa(), s}, 16500, &owned, &granted);
  CHECK(1 == owned.size());
  CHECK(granted.empty());

  // 3.
  owned.clear();
  aa_objects_of({h.aa(), s}, 16501, &owned, &granted);
  REQUIRE(1 == owned.size());
  CHECK(20001 == owned[0].objid);
  REQUIRE(1 == granted.size());
  CHECK(20000 == granted[0].objid);
  aa_session_free(s);
}

/* A temporary table, 30000 of database 1, of owner's with the ACL acl. */
static aa_object_t temp_object(aa_oid_t owner, const std::string &acl) {
  aa_object_t o;

  o.dbid = 1;
  o.objid = 30000;
  o.classid = AA_CLASS_RELATION;
  o.owner = owner;
  o.temp = true;
  o.has_acl = true;
  o.acl = acl;
  return o;
}

// Verify that a temporary object's owner and ACL are the session's alone
// and are never written.
// 1. Set a temporary object's owner and ACL in one session.
// 2. Confirm it finds them, another does not, the owner's list of objects
//    does not have it, and nothing is written.
// 3. Forget it; confirm it is gone.
TEST_CASE("objects: temporary") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  const aa_key_t key(1, 30000);
  std::vector<aa_object_t> owned;
  aa_object_t o;

  // 1.
  aa_set_object(s1, 1, temp_object(16500, "16500,16500,3"));

  // 2.
  REQUIRE(aa_find_object({h.aa(), s1}, key, o));
  CHECK(o.temp);
  CHECK(16500 == o.owner);
  CHECK("16500,16500,3" == o.acl);
  CHECK(!aa_find_object({h.aa(), s2}, key, o));
  aa_objects_of({h.aa(), s1}, 16500, &owned, NULL);
  CHECK(owned.empty());
  commit(s1);
  CHECK(0 == aa_objects(h.aa())->size());
  CHECK(aa_find_object({h.aa(), s1}, key, o));

  // 3.
  aa_forget_object(s1, 1, key);
  CHECK(!aa_find_object({h.aa(), s1}, key, o));
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify that a rollback, whole or to a savepoint, undoes a temporary
// object's owner and ACL as it undoes an object's entry.
// 1. Make a temporary object, and abort: confirm it has no entry. Make it
//    again, and commit.
// 2. Change its ACL, and abort: confirm the ACL is the committed one.
// 3. At level 2 change its owner, and abort level 2: confirm the owner
//    is the committed one; at level 2 change its ACL, commit level 2,
//    abort: confirm the ACL is the committed one.
// 4. Forget it, and abort: confirm the owner and ACL are back.
TEST_CASE("objects: temporary rolled back") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  const aa_key_t key(1, 30000);
  aa_object_t o;
  auto is = [&](aa_oid_t owner, const char *acl) {
    return aa_find_object({h.aa(), s}, key, o) && o.owner == owner &&
           o.acl == acl;
  };

  // 1.
  aa_set_object(s, 1, temp_object(16500, "16500,16500,3"));
  REQUIRE(0 == aa_abort(s));
  CHECK(!aa_find_object({h.aa(), s}, key, o));
  aa_set_object(s, 1, temp_object(16500, "16500,16500,3"));
  commit(s);

  // 2.
  aa_set_object(s, 1, temp_object(16500, "16500,16500,7"));
  CHECK(is(16500, "16500,16500,7"));
  REQUIRE(0 == aa_abort(s));
  CHECK(is(16500, "16500,16500,3"));

  // 3.
  aa_set_object(s, 2, temp_object(16501, "16500,16500,3"));
  CHECK(is(16501, "16500,16500,3"));
  aa_subabort(s, 2);
  CHECK(is(16500, "16500,16500,3"));
  aa_set_object(s, 2, temp_object(16500, "16500,16500,7"));
  aa_subcommit(s, 2);
  REQUIRE(0 == aa_abort(s));
  CHECK(is(16500, "16500,16500,3"));

  // 4.
  aa_forget_object(s, 1, key);
  REQUIRE(0 == aa_abort(s));
  CHECK(is(16500, "16500,16500,3"));
  aa_session_free(s);
}

/* Make a role named name, committed, and return its oid. */
static aa_oid_t new_role(aa_session_t *s, const char *name) {
  aa_role_t r;

  REQUIRE(0 == aa_new_oid(s, r.oid));
  r.rolname = name;
  aa_put_role(s, 1, r);
  commit(s);
  return r.oid;
}

/* Check that s's commit fails with a conflict, and abort it. */
static void conflicts(aa_session_t *s) {
  CHECK(-1 == aa_commit(s));
  CHECK(AA_ERR_CONFLICT == aa_errnum());
  CHECK(0 == aa_abort(s));
}

// Verify that a DROP ROLE and a transaction that names the role cannot
// both commit: the second one fails (../ISSUE.md, issue 1.71).
// 1. For a new owner and for a grantee: a session names a role in an
//    entry, another drops the role and commits; the first one's commit
//    fails.
// 2. The other order: the drop begins, the entry commits; the drop
//    fails, and the role stays.
// 3. A membership that names a role dropped meanwhile fails.
// 4. A drop of a role that a membership now names fails.
// 5. A role that nothing names is dropped.
TEST_CASE("objects: a dropped role and a name of it conflict") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_object_t o;

  // 1.
  aa_oid_t owner = new_role(s1, "owner");
  aa_set_object(s1, 1, table(20000, owner));
  aa_delete_role(s2, 1, owner);
  commit(s2);
  conflicts(s1);
  CHECK(!aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), o));

  aa_oid_t grantee = new_role(s1, "grantee");
  aa_object_t t = table(20001, AA_BOOTSTRAP_SUPERUSER);
  t.has_acl = true;
  t.acl = aa_acl_text({{grantee, AA_BOOTSTRAP_SUPERUSER, AA_SELECT}});
  aa_set_object(s1, 1, t);
  aa_delete_role(s2, 1, grantee);
  commit(s2);
  conflicts(s1);

  // 2.
  aa_oid_t late = new_role(s1, "late");
  aa_delete_role(s2, 1, late);
  aa_set_object(s1, 1, table(20002, late));
  commit(s1);
  conflicts(s2);
  CHECK(nullptr != find_role(*aa_roles(h.aa()), "late"));

  // 3.
  aa_oid_t group = new_role(s1, "group");
  aa_oid_t user = new_role(s1, "user");
  aa_member_t m;
  REQUIRE(0 == aa_new_oid(s1, m.oid));
  m.roleid = group;
  m.member = user;
  m.grantor = AA_BOOTSTRAP_SUPERUSER;
  aa_put_member(s1, 1, m);
  aa_delete_role(s2, 1, user);
  commit(s2);
  conflicts(s1);

  // 4.
  aa_oid_t user2 = new_role(s1, "user2");
  aa_delete_role(s2, 1, user2);
  REQUIRE(0 == aa_new_oid(s1, m.oid));
  m.member = user2;
  aa_put_member(s1, 1, m);
  commit(s1);
  conflicts(s2);
  CHECK(nullptr != find_role(*aa_roles(h.aa()), "user2"));

  // 5.
  aa_delete_role(s2, 1, new_role(s1, "free"));
  commit(s2);
  CHECK(nullptr == find_role(*aa_roles(h.aa()), "free"));
  aa_session_free(s1);
  aa_session_free(s2);
}

/* Whether roleid has SELECT on the table 20000 of the database 1. */
static bool selects(const home_t &h, aa_session_t *s, aa_oid_t roleid) {
  return 0 != aa_object_mask({const_cast<home_t &>(h).aa(), s, 1}, 20000,
                             AA_CLASS_RELATION, roleid, AA_SELECT);
}

// Verify that what a commit takes away is gone from every session once
// aa_commit() returns, before the database's commit, whose data must
// not show to a role that lost it (../ISSUE.md, issue 1.72).
// 1. Grant SELECT on a table to PUBLIC.
// 2. Revoke it, and call aa_commit() alone: another session that had the
//    answer cached is refused, and is told the table moved.
// 3. Abort: it is granted again, in memory and after a restart.
// 4. Revoke and commit: it stays refused.
// 5. Change the owner, and call aa_commit() alone: neither owner has the
//    table. After aa_post_commit() the new one does.
TEST_CASE("objects: a revoke shows before the database commits") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  const aa_acl_item_t mine = {16500, 16500, AA_ALL_RIGHTS_RELATION};
  aa_moved_t moved;

  // 1.
  aa_object_t open = table(20000, 16500);
  open.has_acl = true;
  open.acl = aa_acl_text({mine, {AA_PUBLIC, 16500, AA_SELECT}});
  aa_set_object(s1, 1, open);
  commit(s1);
  CHECK(selects(h, s2, 30000));
  CHECK(aa_objects_moved(s2, 1, moved));

  // 2.
  aa_object_t shut = open;
  shut.acl = aa_acl_text({mine});
  aa_set_object(s1, 1, shut);
  REQUIRE(0 == aa_commit(s1));
  CHECK(!selects(h, s2, 30000));
  CHECK(aa_objects_moved(s2, 1, moved));

  // 3.
  REQUIRE(0 == aa_abort(s1));
  CHECK(selects(h, s2, 30000));
  CHECK(aa_objects_moved(s2, 1, moved));

  // 4.
  aa_set_object(s1, 1, shut);
  commit(s1);
  CHECK(!selects(h, s2, 30000));

  // 5.
  aa_object_t given = shut;
  given.owner = 16501;
  given.acl = aa_acl_text({{16501, 16501, AA_ALL_RIGHTS_RELATION}});
  aa_set_object(s1, 1, given);
  REQUIRE(0 == aa_commit(s1));
  CHECK(!selects(h, s2, 16500));
  CHECK(!selects(h, s2, 16501));
  REQUIRE(0 == aa_post_commit(s1));
  CHECK(selects(h, s2, 16501));
  aa_session_free(s1);
  aa_session_free(s2);
  h.restart();
  CHECK(selects(h, NULL, 16501));
}

/*
 * Whether a session of env's can wait out the commits in flight: false
 * if the commit order is held after 5 s. The thread then stays blocked,
 * as the test has failed.
 */
static bool settles(aa_env_t *env) {
  auto done = std::make_shared<std::promise<void>>();
  std::future<void> settled = done->get_future();

  std::thread([env, done] {
    aa_session_t *s = aa_session_new(env);
    (void)aa_object_settled(s);
    aa_session_free(s);
    done->set_value();
  }).detach();
  return std::future_status::ready == settled.wait_for(std::chrono::seconds(5));
}

// Verify that a commit that drops a role does not keep the commit order
// of the objects' entries (../ISSUE.md, issue 1.82).
// 1. Drop a role with aa_commit() alone: another session does not wait.
// 2. Fail a drop's commit, and free the session with no aa_abort():
//    another session does not wait.
// 3. Free a session between aa_commit() and aa_post_commit() of a change
//    of an entry: another session does not wait.
TEST_CASE("objects: a role's drop keeps no commit order") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());

  // 1.
  aa_oid_t a = new_role(s1, "a");
  aa_delete_role(s1, 1, a);
  REQUIRE(0 == aa_commit(s1));
  REQUIRE(settles(h.aa()));
  aa_session_free(s1);

  // 2.
  s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_oid_t b = new_role(s1, "b");
  aa_delete_role(s1, 1, b);
  aa_delete_role(s2, 1, b);
  REQUIRE(0 == aa_commit(s2));
  CHECK(-1 == aa_commit(s1));
  aa_session_free(s1);
  REQUIRE(settles(h.aa()));
  aa_session_free(s2);

  // 3.
  s1 = aa_session_new(h.aa());
  aa_set_object(s1, 1, table(20000, AA_BOOTSTRAP_SUPERUSER));
  REQUIRE(0 == aa_commit(s1));
  aa_session_free(s1);
  REQUIRE(settles(h.aa()));
}

// Verify that a role's drop does not fail a concurrent change of other
// roles, whose copy still holds the dropped role's membership
// (../ISSUE.md, issue 1.83).
// 1. Make the role u a member of the role g.
// 2. A session adds another role, and does not commit.
// 3. A second session drops u and its membership, and commits.
// 4. The first session commits, and both changes hold.
TEST_CASE("objects: a drop fails no unrelated role change") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());

  // 1.
  aa_oid_t g = new_role(s1, "g");
  aa_oid_t u = new_role(s1, "u");
  aa_member_t m;
  REQUIRE(0 == aa_new_oid(s1, m.oid));
  m.roleid = g;
  m.member = u;
  m.grantor = AA_BOOTSTRAP_SUPERUSER;
  aa_put_member(s1, 1, m);
  commit(s1);

  // 2.
  aa_role_t x;
  REQUIRE(0 == aa_new_oid(s1, x.oid));
  x.rolname = "x";
  aa_put_role(s1, 1, x);

  // 3.
  aa_delete_member(s2, 1, m.oid);
  aa_delete_role(s2, 1, u);
  commit(s2);

  // 4.
  CHECK(0 == aa_commit(s1));
  CHECK(0 == aa_post_commit(s1));
  CHECK(nullptr != find_role(*aa_roles(h.aa()), "x"));
  CHECK(nullptr == find_role(*aa_roles(h.aa()), "u"));
  aa_session_free(s1);
  aa_session_free(s2);
}
