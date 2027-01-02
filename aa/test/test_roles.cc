/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_roles.cc -- pg_global's roles: as initdb makes them, as role DDL
 * changes them, and as two sessions changing one conflict.
 */
#include "doctest.h"

#include <atomic>
#include <thread>

#include "home.h"

// Verify that aa_create() makes the superuser and PostgreSQL's
// predefined roles, and pg_monitor's memberships.
// 1. Make and read pg_global.
// 2. Confirm the superuser, oid 10, is SUPERUSER LOGIN, not REPLICATION.
// 3. Confirm the 16 predefined roles, and pg_monitor's 3 memberships.
// 4. Confirm the next oid is the first normal one past the memberships.
TEST_CASE("roles: as initdb makes them") {
  // 1.
  home_t h;
  auto roles = aa_roles(h.aa());

  // 2.
  const aa_role_t *admin = find_role(*roles, "admin");
  REQUIRE(nullptr != admin);
  CHECK(AA_BOOTSTRAP_SUPERUSER == admin->oid);
  CHECK(admin->rolsuper);
  CHECK(admin->rolcanlogin);
  CHECK(!admin->rolreplication);
  CHECK(!admin->has_password);

  // 3.
  CHECK(17 == roles->roles.size());
  CHECK(nullptr != find_role(*roles, "pg_database_owner"));
  REQUIRE(3 == roles->members.size());
  for (const aa_member_t &m : roles->members)
    CHECK(3373 == m.member);

  // 4.
  aa_session_t *s = aa_session_new(h.aa());
  aa_oid_t oid;
  REQUIRE(0 == aa_new_oid(s, oid));
  CHECK(AA_FIRST_NORMAL_OID + 3 == oid);
  aa_session_free(s);
}

// Verify that a home with no pg_global is refused, by its own error.
// 1. Make a home without pg_global.
// 2. Read it with aa_load().
// 3. Confirm AA_ERR_NODB.
TEST_CASE("roles: no pg_global") {
  // 1.
  home_t h(false);
  aa_env_t *env = NULL;

  // 2.
  CHECK(-1 == aa_load(h.sm(), &env));

  // 3.
  CHECK(AA_ERR_NODB == aa_errnum());
}

// Verify that a role made in a session is its own until the commit,
// then every session's, and survives a restart.
// 1. In one session, make a role with a password and a VALID UNTIL.
// 2. Confirm that session sees it, another does not.
// 3. Commit; confirm the other sees it, told once its roles moved.
// 4. Restart; confirm the role reads back the same.
TEST_CASE("roles: create, commit, restart") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_role_t role;

  // 1.
  REQUIRE(0 == aa_new_oid(s1, role.oid));
  role.rolname = "alice";
  role.rolcanlogin = true;
  role.has_password = true;
  role.rolpassword = "SCRAM-SHA-256$4096:salt$key:server";
  role.has_validuntil = true;
  role.rolvaliduntil = 123456789;
  aa_put_role(s1, 1, role);

  // 2.
  CHECK(nullptr != find_role(*aa_session_roles(s1), "alice"));
  CHECK(nullptr == find_role(*aa_session_roles(s2), "alice"));
  (void)aa_roles_moved(s2);

  // 3.
  REQUIRE(0 == aa_commit(s1));
  REQUIRE(0 == aa_post_commit(s1));
  CHECK(nullptr != find_role(*aa_session_roles(s2), "alice"));
  CHECK(aa_roles_moved(s2));
  CHECK(!aa_roles_moved(s2));
  CHECK(!aa_roles_moved(s1));
  aa_session_free(s1);
  aa_session_free(s2);

  // 4.
  h.restart();
  const aa_role_t *back = find_role(*aa_roles(h.aa()), "alice");
  REQUIRE(nullptr != back);
  CHECK(role.oid == back->oid);
  CHECK(back->rolcanlogin);
  CHECK(role.rolpassword == back->rolpassword);
  CHECK(back->has_validuntil);
  CHECK(123456789 == back->rolvaliduntil);
}

// Verify that a session's own role commit does not hide another's before
// it: a session that had not seen the other's is told its roles moved.
// 1. Two sessions, each up to date.
// 2. The second makes a role and commits; the first does not ask.
// 3. The first makes a role and commits.
// 4. Confirm the first is told its roles moved, once.
TEST_CASE("roles: an own commit does not hide another's") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_role_t bob, carol;

  // 1.
  (void)aa_roles_moved(s1);
  (void)aa_roles_moved(s2);

  // 2.
  REQUIRE(0 == aa_new_oid(s2, bob.oid));
  bob.rolname = "bob";
  aa_put_role(s2, 1, bob);
  REQUIRE(0 == aa_commit(s2));
  REQUIRE(0 == aa_post_commit(s2));

  // 3.
  REQUIRE(0 == aa_new_oid(s1, carol.oid));
  carol.rolname = "carol";
  aa_put_role(s1, 1, carol);
  REQUIRE(0 == aa_commit(s1));
  REQUIRE(0 == aa_post_commit(s1));

  // 4.
  CHECK(aa_roles_moved(s1));
  CHECK(!aa_roles_moved(s1));
  aa_session_free(s1);
  aa_session_free(s2);
}

// Verify that two sessions changing one role conflict, the second to
// commit failing and writing nothing.
// 1. Two sessions each rename the superuser.
// 2. Commit the first.
// 3. Commit the second: AA_ERR_CONFLICT.
// 4. Confirm the first's name stands, after a restart too.
TEST_CASE("roles: conflict") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());

  // 1.
  aa_role_t r1 = *find_role(*aa_roles(h.aa()), "admin");
  aa_role_t r2 = r1;
  r1.rolname = "one";
  r2.rolname = "two";
  aa_put_role(s1, 1, r1);
  aa_put_role(s2, 1, r2);

  // 2.
  REQUIRE(0 == aa_commit(s1));

  // 3.
  CHECK(-1 == aa_commit(s2));
  CHECK(AA_ERR_CONFLICT == aa_errnum());
  CHECK(0 == aa_abort(s2));

  // 4.
  CHECK(nullptr != find_role(*aa_roles(h.aa()), "one"));
  CHECK(nullptr == find_role(*aa_roles(h.aa()), "two"));
  aa_session_free(s1);
  aa_session_free(s2);
  h.restart();
  CHECK(nullptr != find_role(*aa_roles(h.aa()), "one"));
}

// Verify that a change of a role or a membership, made from a row that
// another session's commit changed or dropped since it was read, fails, and
// does not bring the old row back.
// 1. Make a superuser r, and its membership m in pg_monitor.
// 2. A session reads both. Another takes SUPERUSER from r and ADMIN from m,
//    and commits.
// 3. The first changes r's password, and then m's INHERIT, from the rows
//    that it read: each fails with AA_ERR_CONFLICT. Abort.
// 4. Confirm that r has no SUPERUSER and m no ADMIN; the first session
//    reads them again, and its changes commit.
// 5. The first reads both again. Another drops both. The first's changes
//    fail, and neither comes back.
TEST_CASE("roles: a change of a row another changed since its read") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_session_t *other = aa_session_new(h.aa());
  aa_role_t r;
  aa_member_t m;

  // 1.
  REQUIRE(0 == aa_new_oid(other, r.oid));
  r.rolname = "r";
  r.rolsuper = true;
  aa_put_role(other, 1, r);
  REQUIRE(0 == aa_new_oid(other, m.oid));
  m.roleid = 3373;
  m.member = r.oid;
  m.grantor = AA_BOOTSTRAP_SUPERUSER;
  m.admin_option = true;
  aa_put_member(other, 1, m);
  REQUIRE(0 == aa_commit(other));

  // The role r and the membership m, changed from what was read.
  auto change = [&](const aa_role_t &old_r, const aa_member_t &old_m) {
    aa_role_t new_r = old_r;
    aa_member_t new_m = old_m;
    new_r.has_password = true;
    new_r.rolpassword = "secret";
    new_m.inherit_option = true;
    CHECK(-1 == aa_replace_role(s, 1, old_r, new_r));
    CHECK(AA_ERR_CONFLICT == aa_errnum());
    CHECK(-1 == aa_replace_member(s, 1, old_m, new_m));
    CHECK(AA_ERR_CONFLICT == aa_errnum());
    REQUIRE(0 == aa_abort(s));
  };

  // 2.
  aa_role_t less_r = r;
  aa_member_t less_m = m;
  less_r.rolsuper = false;
  less_m.admin_option = false;
  CHECK(0 == aa_replace_role(other, 1, r, less_r));
  CHECK(0 == aa_replace_member(other, 1, m, less_m));
  REQUIRE(0 == aa_commit(other));

  // 3.
  change(r, m);

  // 4.
  CHECK(!find_role(*aa_roles(h.aa()), "r")->rolsuper);
  CHECK(!aa_roles(h.aa())->members.back().admin_option);
  r = less_r;
  r.rolconnlimit = 7;
  m = less_m;
  m.set_option = false;
  CHECK(0 == aa_replace_role(s, 1, less_r, r));
  CHECK(0 == aa_replace_member(s, 1, less_m, m));
  REQUIRE(0 == aa_commit(s));
  CHECK(7 == find_role(*aa_roles(h.aa()), "r")->rolconnlimit);
  CHECK(!aa_roles(h.aa())->members.back().set_option);

  // 5.
  aa_delete_member(other, 1, m.oid);
  aa_delete_role(other, 1, r.oid);
  REQUIRE(0 == aa_commit(other));
  change(r, m);
  aa_session_free(s);
  aa_session_free(other);
  h.restart();
  CHECK(nullptr == find_role(*aa_roles(h.aa()), "r"));
  CHECK(3 == aa_roles(h.aa())->members.size());
}

// Verify that of two sessions that make one membership, or two roles of one
// name, the second to commit fails, and its row is not written.
// 1. Two sessions each make a role "r" of its own oid. Commit the first;
//    the second fails with AA_ERR_CONFLICT.
// 2. Two sessions each make r a member of pg_monitor, by one grantor.
//    Commit the first; the second fails likewise.
// 3. Confirm that the first's rows alone are there, after a restart too.
TEST_CASE("roles: two sessions make one row") {
  home_t h;
  aa_session_t *s1 = aa_session_new(h.aa());
  aa_session_t *s2 = aa_session_new(h.aa());
  aa_role_t r1, r2;
  aa_member_t m1, m2;

  // 1.
  REQUIRE(0 == aa_new_oid(s1, r1.oid));
  REQUIRE(0 == aa_new_oid(s2, r2.oid));
  CHECK(r1.oid != r2.oid);
  r1.rolname = r2.rolname = "r";
  aa_put_role(s1, 1, r1);
  aa_put_role(s2, 1, r2);
  REQUIRE(0 == aa_commit(s1));
  CHECK(-1 == aa_commit(s2));
  CHECK(AA_ERR_CONFLICT == aa_errnum());
  REQUIRE(0 == aa_abort(s2));

  // 2.
  REQUIRE(0 == aa_new_oid(s1, m1.oid));
  m1.roleid = 3373;
  m1.member = r1.oid;
  m1.grantor = AA_BOOTSTRAP_SUPERUSER;
  m2 = m1;
  REQUIRE(0 == aa_new_oid(s2, m2.oid));
  aa_put_member(s1, 1, m1);
  aa_put_member(s2, 1, m2);
  REQUIRE(0 == aa_commit(s1));
  CHECK(-1 == aa_commit(s2));
  CHECK(AA_ERR_CONFLICT == aa_errnum());
  REQUIRE(0 == aa_abort(s2));
  aa_session_free(s1);
  aa_session_free(s2);

  // 3.
  for (int i = 0; i < 2; i++) {
    const std::shared_ptr<const aa_roles_t> all = aa_roles(h.aa());
    CHECK(r1.oid == find_role(*all, "r")->oid);
    CHECK(18 == all->roles.size());
    CHECK(4 == all->members.size());
    CHECK(m1.oid == all->members.back().oid);
    h.restart();
  }
}

// Verify that the last oid is given, and that the draws after it fail.
// 1. Put the sequence at the last oid, UINT32_MAX.
// 2. Draw it.
// 3. Draw twice more: each fails with AA_ERR_LIMIT.
TEST_CASE("roles: no oid is left") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  sm_session_t *sm;
  aa_oid_t oid = 0;

  // 1.
  REQUIRE(0 == sm_opendb(h.sm(), AA_DBNAME, NULL, &sm));
  REQUIRE(0 == sm_begin(sm, SM_XCT_READ_COMMITTED, 0));
  REQUIRE(0 == sm_rmseq(sm, "role_oid"));
  REQUIRE(0 == sm_mkseq(sm, "role_oid", UINT32_MAX, 1));
  REQUIRE(0 == sm_commit(sm));
  REQUIRE(0 == sm_closedb(sm));

  // 2.
  CHECK(0 == aa_new_oid(s, oid));
  CHECK(UINT32_MAX == oid);

  // 3.
  for (int i = 0; i < 2; i++) {
    CHECK(-1 == aa_new_oid(s, oid));
    CHECK(AA_ERR_LIMIT == aa_errnum());
  }
  aa_session_free(s);
}

// Verify that a pg_global that lacks one of its tables is not loaded, and
// that a commit that needs the table fails, changing nothing.
// 1. In a new home for each table, drop it from pg_global.
// 2. Load: AA_ERR_NOTABLE, which names the table.
// 3. In the state loaded before, commit a role, a membership and a revoke:
//    AA_ERR_NOTABLE. Abort, and confirm that the state is as it was.
TEST_CASE("roles: a pg_global that lacks a table") {
  for (const char *name : {"pg_authid", "pg_auth_members", "pg_object"}) {
    CAPTURE(name);
    home_t h;
    aa_env_t *env = NULL;
    sm_session_t *sm;
    uint64_t table;

    // 1.
    REQUIRE(0 == sm_opendb(h.sm(), AA_DBNAME, NULL, &sm));
    REQUIRE(0 == sm_begin(sm, SM_XCT_READ_COMMITTED, 0));
    bool found;
    REQUIRE(0 == sm_cat_table_oid(sm, SM_NSP_PUBLIC, name, &table, found));
    REQUIRE(found);
    REQUIRE(0 == sm_cat_drop_table(sm, table));
    REQUIRE(0 == sm_commit(sm));
    REQUIRE(0 == sm_closedb(sm));

    // 2.
    CHECK(-1 == aa_load(h.sm(), &env));
    CHECK(AA_ERR_NOTABLE == aa_errnum());
    CHECK(std::string::npos != std::string(aa_errmsg()).find(name));

    // 3.
    const std::string state = dump(h.aa());
    aa_session_t *s = aa_session_new(h.aa());
    aa_role_t r;
    aa_member_t m;
    aa_object_t db;
    r.oid = 20000;
    r.rolname = "r";
    m.oid = 20001;
    m.roleid = 3373;
    m.member = r.oid;
    m.grantor = AA_BOOTSTRAP_SUPERUSER;
    db.dbid = 1;
    db.classid = AA_CLASS_DATABASE;
    db.owner = AA_BOOTSTRAP_SUPERUSER;
    db.has_acl = true;
    aa_put_role(s, 1, r);
    aa_put_member(s, 1, m);
    aa_set_object(s, 1, db);
    CHECK(-1 == aa_commit(s));
    CHECK(AA_ERR_NOTABLE == aa_errnum());
    CHECK(0 == aa_abort(s));
    CHECK(state == dump(h.aa()));
    aa_session_free(s);
  }
}

// Verify that dropping a role and its membership is written.
// 1. Delete pg_read_all_settings and its membership in pg_monitor.
// 2. Commit.
// 3. Restart; confirm both are gone.
TEST_CASE("roles: delete") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());

  // 1.
  auto roles = aa_roles(h.aa());
  for (const aa_member_t &m : roles->members)
    if (3374 == m.roleid)
      aa_delete_member(s, 1, m.oid);
  aa_delete_role(s, 1, 3374);

  // 2.
  REQUIRE(0 == aa_commit(s));
  aa_session_free(s);

  // 3.
  h.restart();
  roles = aa_roles(h.aa());
  CHECK(nullptr == find_role(*roles, "pg_read_all_settings"));
  CHECK(2 == roles->members.size());
}

// Verify that threads reading the roles and objects snapshots without a
// lock see each snapshot whole while another session replaces both.
// 1. Start four reader threads that read aa_roles() and aa_objects().
// 2. Replace both snapshots twenty times in a writer session.
// 3. Join the readers; confirm every snapshot read was complete.
TEST_CASE("roles: concurrent readers while snapshots are replaced") {
  home_t h;
  std::atomic<bool> stop{false};
  std::atomic<int> bad{0};
  std::thread readers[4];

  // 1.
  for (std::thread &t : readers)
    t = std::thread([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        auto r = aa_roles(h.aa());
        auto o = aa_objects(h.aa());
        if (nullptr == find_role(*r, "admin") || o->size() > 20)
          bad.fetch_add(1, std::memory_order_relaxed);
      }
    });

  // 2.
  aa_session_t *s = aa_session_new(h.aa());
  for (int i = 0; i < 20; i++) {
    aa_role_t role;
    aa_object_t obj;
    REQUIRE(0 == aa_new_oid(s, role.oid));
    role.rolname = "r" + std::to_string(i);
    aa_put_role(s, 1, role);
    obj.dbid = 1;
    obj.objid = 20000 + i;
    obj.classid = AA_CLASS_RELATION;
    obj.owner = role.oid;
    aa_set_object(s, 1, obj);
    REQUIRE(0 == aa_commit(s));
    REQUIRE(0 == aa_post_commit(s));
  }
  aa_session_free(s);

  // 3.
  stop.store(true, std::memory_order_relaxed);
  for (std::thread &t : readers)
    t.join();
  CHECK(0 == bad.load());
}

// Verify that a subtransaction's abort undoes its role and membership
// changes alone, and that the commit writes what is left.
// 1. Commit two roles and a membership between them.
// 2. At level 1 add a role. At level 2 delete the membership and the
//    added role, and add another; abort level 2.
// 3. Delete the membership at level 2, commit level 2 into level 1, then
//    abort a new level 2: the delete stays.
// 4. Delete it at level 2 alone, abort, commit: the membership is there.
TEST_CASE("roles: a subtransaction's abort undoes its role changes") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_role_t a, b, c;
  aa_member_t m;

  // 1.
  REQUIRE(0 == aa_new_oid(s, a.oid));
  REQUIRE(0 == aa_new_oid(s, b.oid));
  REQUIRE(0 == aa_new_oid(s, c.oid));
  REQUIRE(0 == aa_new_oid(s, m.oid));
  a.rolname = "a";
  b.rolname = "b";
  c.rolname = "c";
  m.roleid = a.oid;
  m.member = b.oid;
  m.grantor = AA_BOOTSTRAP_SUPERUSER;
  aa_put_role(s, 1, a);
  aa_put_role(s, 1, b);
  aa_put_member(s, 1, m);
  REQUIRE(0 == aa_commit(s));
  REQUIRE(0 == aa_post_commit(s));
  const size_t members = aa_roles(h.aa())->members.size();

  // 2.
  aa_put_role(s, 1, c);
  aa_delete_member(s, 2, m.oid);
  aa_delete_role(s, 2, c.oid);
  aa_subabort(s, 2);
  CHECK(members == aa_session_roles(s)->members.size());
  CHECK(nullptr != find_role(*aa_session_roles(s), "c"));

  // 3.
  aa_delete_member(s, 2, m.oid);
  aa_subcommit(s, 2);
  aa_subabort(s, 2);
  CHECK(members - 1 == aa_session_roles(s)->members.size());
  REQUIRE(0 == aa_abort(s));

  // 4.
  aa_delete_member(s, 2, m.oid);
  aa_subabort(s, 2);
  REQUIRE(0 == aa_commit(s));
  REQUIRE(0 == aa_post_commit(s));
  CHECK(members == aa_roles(h.aa())->members.size());
  aa_session_free(s);
}

// Verify that a commit of role changes leaves nothing for a later
// subtransaction's abort to undo, if the caller has no more to commit
// and does not call aa_post_commit().
// 1. Commit a role, without aa_post_commit().
// 2. Abort a subtransaction that changed nothing: the role is there.
// 3. Add a role at level 2, and abort level 2. Another session commits
//    a role: the first session sees it, so it kept no old snapshot.
TEST_CASE("roles: a commit leaves no role change to undo") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_session_t *other = aa_session_new(h.aa());
  aa_role_t a, b, c;

  // 1.
  REQUIRE(0 == aa_new_oid(s, a.oid));
  REQUIRE(0 == aa_new_oid(s, b.oid));
  REQUIRE(0 == aa_new_oid(s, c.oid));
  a.rolname = "a";
  b.rolname = "b";
  c.rolname = "c";
  aa_put_role(s, 1, a);
  REQUIRE(0 == aa_commit(s));

  // 2.
  SUBCASE("an abort of no change") {
    aa_subabort(s, 1);
    CHECK(nullptr != find_role(*aa_session_roles(s), "a"));
  }

  // 3.
  SUBCASE("an abort of a later change") {
    aa_put_role(s, 2, b);
    aa_subabort(s, 2);
    CHECK(nullptr == find_role(*aa_session_roles(s), "b"));
    aa_put_role(other, 1, c);
    REQUIRE(0 == aa_commit(other));
    CHECK(nullptr != find_role(*aa_session_roles(s), "a"));
    CHECK(nullptr != find_role(*aa_session_roles(s), "c"));
  }
  aa_session_free(other);
  aa_session_free(s);
}

// Verify that a database to forget does not keep the roles' snapshot of
// an aborted subtransaction, and that each abort undoes its own.
// 1. Commit an owner of an object in each of databases 1 and 2.
// 2. Forget database 1 at level 1. At level 2 forget database 2 and add
//    a role; abort level 2.
// 3. Another session commits a role: the first session sees it.
// 4. Commit: database 1's entry is gone, and database 2's is there.
TEST_CASE("roles: an abort with a database to forget drops the snapshot") {
  home_t h;
  aa_session_t *s = aa_session_new(h.aa());
  aa_session_t *other = aa_session_new(h.aa());
  aa_role_t a, b;
  aa_object_t o, found;

  // 1.
  REQUIRE(0 == aa_new_oid(s, a.oid));
  REQUIRE(0 == aa_new_oid(s, b.oid));
  a.rolname = "a";
  b.rolname = "b";
  o.objid = 20000;
  o.classid = AA_CLASS_DATABASE;
  o.owner = AA_BOOTSTRAP_SUPERUSER;
  for (uint64_t dbid : {1, 2}) {
    o.dbid = dbid;
    aa_set_object(s, 1, o);
  }
  REQUIRE(0 == aa_commit(s));
  REQUIRE(0 == aa_post_commit(s));

  // 2.
  aa_forget_database(s, 1, 1);
  aa_forget_database(s, 2, 2);
  aa_put_role(s, 2, a);
  aa_subabort(s, 2);
  CHECK(nullptr == find_role(*aa_session_roles(s), "a"));

  // 3.
  aa_put_role(other, 1, b);
  REQUIRE(0 == aa_commit(other));
  CHECK(nullptr != find_role(*aa_session_roles(s), "b"));

  // 4.
  REQUIRE(0 == aa_commit(s));
  REQUIRE(0 == aa_post_commit(s));
  CHECK(!aa_find_object({h.aa(), NULL}, aa_key_t(1, 20000), found));
  CHECK(aa_find_object({h.aa(), NULL}, aa_key_t(2, 20000), found));
  aa_session_free(other);
  aa_session_free(s);
}
