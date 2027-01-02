/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_faults.cc -- what is granted after a call of sm fails: each call in
 * turn, in a load, in a commit before and after the database's, and in an
 * abort (AA_DESIGN.md section 5).
 */
#include "doctest.h"

#include "aa_internal.h"
#include "home.h"
#include "sm_wrap.h"

#include <map>
#include <set>

/* Roles of every round, and a role that is granted nothing by name. */
#define P 16400
#define Q 16401
#define R 16402
#define NOBODY 16499

/* The first oid of the roles and memberships that a round makes. */
#define ROUND_OID 17000

/* An entry of the database dbid, with the ACL items, or none if empty. */
static aa_object_t entry(uint64_t dbid, aa_oid_t objid, aa_oid_t owner,
                         const std::vector<aa_acl_item_t> &items = {}) {
  aa_object_t o;

  o.dbid = dbid;
  o.objid = objid;
  o.classid = 0 == objid ? AA_CLASS_DATABASE : AA_CLASS_RELATION;
  o.owner = owner;
  o.has_acl = !items.empty();
  o.acl = aa_acl_text(items);
  return o;
}

/* A role by oid, its name made of it. */
static aa_role_t role(aa_oid_t oid, int32_t limit = -1) {
  aa_role_t r;

  r.oid = oid;
  r.rolname = "r" + std::to_string(oid);
  r.rolconnlimit = limit;
  r.has_password = true;
  r.rolpassword = "secret";
  return r;
}

/* The membership oid of member in the role roleid. */
static aa_member_t membership(aa_oid_t oid, aa_oid_t roleid, aa_oid_t member,
                              bool admin = false) {
  aa_member_t m;

  m.oid = oid;
  m.roleid = roleid;
  m.member = member;
  m.grantor = AA_BOOTSTRAP_SUPERUSER;
  m.inherit_option = true;
  m.admin_option = admin;
  return m;
}

/*
 * Commit the state that a round begins from, whatever the one before left:
 * P, Q and R; the roles base and base + 1, and a membership of each in P;
 * and the entries that change_objects() changes. base is new in each round,
 * as no oid of a dropped role is used again.
 */
static void begin_round(aa_env_t *env, aa_oid_t base) {
  const uint64_t all = AA_ALL_RIGHTS_RELATION;
  aa_session_t *s = aa_session_new(env);
  const std::shared_ptr<const aa_roles_t> roles = aa_roles(env);

  REQUIRE(0 == aa_object_settled(s));
  for (const aa_member_t &m : roles->members)
    if (m.oid >= ROUND_OID)
      aa_delete_member(s, 1, m.oid);
  for (const aa_role_t &r : roles->roles)
    if (r.oid >= ROUND_OID)
      aa_delete_role(s, 1, r.oid);
  for (aa_oid_t oid : {P, Q, R, (int)base, (int)base + 1})
    aa_put_role(s, 1, role(oid));
  aa_put_member(s, 1, membership(base, P, base));
  aa_put_member(s, 1, membership(base + 1, P, base + 1));
  aa_set_object(s, 1, entry(1, 20000, P, {{P, P, all}, {Q, P, AA_SELECT}}));
  aa_set_object(
      s, 1, entry(1, 20001, P, {{P, P, all}, {Q, P, AA_SELECT | AA_UPDATE}}));
  aa_set_object(s, 1, entry(1, 20002, P, {{P, P, all}}));
  aa_set_object(s, 1, entry(1, 20004, P));
  aa_set_object(s, 1, entry(2, 0, P));
  aa_set_object(s, 1, entry(2, 20000, P));
  for (aa_oid_t none : {0, 12000, 20003})
    aa_forget_object(s, 1, aa_key_t(1, none));
  REQUIRE(0 == aa_commit(s));
  REQUIRE(0 == aa_post_commit(s));
  aa_session_free(s);
}

/* Change a limit, add a role and its membership, change the membership
 * base, and drop the role base + 1 and its membership. */
static void change_roles(aa_session_t *s, aa_oid_t base) {
  REQUIRE(0 == aa_object_settled(s));
  aa_put_role(s, 1, role(Q, 5));
  aa_put_role(s, 1, role(base + 2));
  aa_put_member(s, 1, membership(base + 2, P, base + 2));
  aa_put_member(s, 1, membership(base, P, base, true));
  aa_delete_member(s, 1, base + 1);
  aa_delete_role(s, 1, base + 1);
}

/*
 * Change entries in each way: 20000 a new owner and ACL; 20001 a revoke;
 * 20002 a grant; 20003 new; 20004 gone; 12000, an object of initdb's with
 * no entry, a grant; CONNECT on the database 1 taken from PUBLIC; and the
 * database 2 dropped.
 */
static void change_objects(aa_session_t *s) {
  const uint64_t all = AA_ALL_RIGHTS_RELATION;
  const aa_oid_t admin = AA_BOOTSTRAP_SUPERUSER;

  aa_set_object(s, 1, entry(1, 20000, Q, {{Q, Q, all}, {R, Q, AA_SELECT}}));
  aa_set_object(s, 1, entry(1, 20001, P, {{P, P, all}, {Q, P, AA_SELECT}}));
  aa_set_object(s, 1, entry(1, 20002, P, {{P, P, all}, {R, P, AA_SELECT}}));
  aa_set_object(s, 1, entry(1, 20003, Q));
  aa_forget_object(s, 1, aa_key_t(1, 20004));
  aa_set_object(
      s, 1,
      entry(1, 12000, admin, {{admin, admin, all}, {P, admin, AA_SELECT}}));
  aa_set_object(s, 1,
                entry(1, 0, admin, {{admin, admin, AA_ALL_RIGHTS_DATABASE}}));
  aa_forget_database(s, 1, 2);
}

/* What P, Q, R and a role of no grant hold on each object that stays. */
static std::map<std::pair<aa_oid_t, aa_oid_t>, uint64_t> held(aa_env_t *env) {
  std::map<std::pair<aa_oid_t, aa_oid_t>, uint64_t> out;

  for (aa_oid_t objid : {0, 12000, 20000, 20001, 20002})
    for (aa_oid_t roleid : {P, Q, R, NOBODY})
      out[{objid, roleid}] = aa_object_mask(
          env, NULL, 1, objid,
          0 == objid ? AA_CLASS_DATABASE : AA_CLASS_RELATION, roleid, ~0ULL);
  return out;
}

/* Check that nobody holds what he did not both before and after. */
static void
check_no_more(const std::map<std::pair<aa_oid_t, aa_oid_t>, uint64_t> &now,
              const std::map<std::pair<aa_oid_t, aa_oid_t>, uint64_t> &before,
              const std::map<std::pair<aa_oid_t, aa_oid_t>, uint64_t> &after) {
  for (const auto &[who, mask] : now) {
    CAPTURE(who.first);
    CAPTURE(who.second);
    CHECK(0 == (mask & ~(before.at(who) & after.at(who))));
  }
}

// Verify that a transaction in which any one call of sm fails leaves no more
// granted than both before it and after it, in memory as at a restart.
// 1. Commit a transaction that changes roles, memberships and entries in
//    each way, and count aa_commit()'s calls of sm, and aa_post_commit()'s.
// 2. Do it again once for each of those calls, from the same state, with
//    that call failing.
// 3. If aa_commit() fails, abort: the state is the one before.
// 4. If aa_post_commit() fails: the role changes stand, and nobody holds a
//    privilege that he did not have both before and after.
// 5. Each time, pg_global read anew is the state in memory, and the commit
//    order is free.
// 6. Confirm that each kind of call failed, and restart.
TEST_CASE("faults: each call of a commit fails") {
  home_t h;
  aa_oid_t base = ROUND_OID;
  std::set<std::string> failed;

  // 1.
  begin_round(h.aa(), base);
  aa_session_t *s = aa_session_new(h.aa());
  change_roles(s, base);
  change_objects(s);
  sm_wrap.calls = 0;
  REQUIRE(0 == aa_commit(s));
  const int commit_calls = sm_wrap.calls;
  REQUIRE(0 == aa_post_commit(s));
  const int all_calls = sm_wrap.calls;
  aa_session_free(s);
  const auto after = held(h.aa());
  CHECK(0 < commit_calls);
  CHECK(commit_calls < all_calls);

  // 2.
  for (int k = 1; k <= all_calls; k++) {
    base += 10;
    begin_round(h.aa(), base);
    const std::string state = dump(h.aa());
    const auto before = held(h.aa());
    s = aa_session_new(h.aa());
    change_roles(s, base);
    change_objects(s);
    sm_wrap.calls = 0;
    sm_wrap.failed.clear();
    sm_wrap.fail_at = k;
    const int rc = aa_commit(s);
    CAPTURE(k);
    if (k <= commit_calls) {
      // 3.
      CAPTURE(sm_wrap.failed);
      CHECK(-1 == rc);
      CHECK(AA_ERR_SM == aa_errnum());
      CHECK(state == dump(h.aa()));
      CHECK(0 == aa_abort(s));
      CHECK(state == dump(h.aa()));
    } else {
      // 4.
      CHECK(0 == rc);
      CHECK(-1 == aa_post_commit(s));
      CAPTURE(sm_wrap.failed);
      CHECK(AA_ERR_SM == aa_errnum());
      check_no_more(held(h.aa()), before, after);
      const std::shared_ptr<const aa_roles_t> roles = aa_roles(h.aa());
      CHECK(nullptr != find_role(*roles, role(base + 2).rolname.c_str()));
      CHECK(nullptr == find_role(*roles, role(base + 1).rolname.c_str()));
    }
    // 5.
    CHECK(0 == sm_wrap.fail_at);
    failed.insert(sm_wrap.failed);
    CHECK(dump(h.aa()) == dump_stored(h.sm()));
    CHECK(!h.aa()->objects_order_held);
    aa_session_free(s);
  }

  // 6.
  CHECK(failed ==
        std::set<std::string>{"sm_begin", "sm_cat_table_oid", "sm_commit",
                              "sm_opendb", "sm_row_scannxt", "sm_row_scanopen",
                              "sm_tbl_deform", "sm_tbl_delete", "sm_tbl_insert",
                              "sm_tbl_open", "sm_tbl_read", "sm_tbl_update",
                              "sm_type_in", "sm_type_out"});
  const std::string state = dump(h.aa());
  h.restart();
  CHECK(state == dump(h.aa()));
}

// Verify that an abort in which any one call of sm fails leaves no more
// granted than before the transaction, nor than after it.
// 1. Commit changes of entries in pg_global, fail the database's commit,
//    and abort: the state is the one before. Count aa_abort()'s calls.
// 2. Do it again once for each of those calls, with that call failing:
//    nobody holds a privilege that he did not have both before and after.
// 3. Each time, pg_global read anew is the state in memory, and the commit
//    order is free.
TEST_CASE("faults: each call of an abort fails") {
  home_t h;
  aa_oid_t base = ROUND_OID;
  int calls = 0;

  // What the transaction would grant.
  begin_round(h.aa(), base);
  aa_session_t *s = aa_session_new(h.aa());
  change_objects(s);
  REQUIRE(0 == aa_commit(s));
  REQUIRE(0 == aa_post_commit(s));
  aa_session_free(s);
  const auto after = held(h.aa());

  // The round 0 is the one of step 1.
  for (int k = 0; k <= calls; k++) {
    base += 10;
    begin_round(h.aa(), base);
    const std::string state = dump(h.aa());
    const auto before = held(h.aa());
    s = aa_session_new(h.aa());
    change_objects(s);
    REQUIRE(0 == aa_commit(s));
    CHECK(state != dump(h.aa()));
    sm_wrap.calls = 0;
    sm_wrap.fail_at = k;
    const int rc = aa_abort(s);
    CAPTURE(k);
    CAPTURE(sm_wrap.failed);
    if (0 == k) {
      // 1.
      calls = sm_wrap.calls;
      CHECK(0 < calls);
      CHECK(0 == rc);
      CHECK(state == dump(h.aa()));
    } else {
      // 2.
      CHECK(-1 == rc);
      CHECK(AA_ERR_SM == aa_errnum());
      check_no_more(held(h.aa()), before, after);
    }
    // 3.
    CHECK(0 == sm_wrap.fail_at);
    CHECK(dump(h.aa()) == dump_stored(h.sm()));
    CHECK(!h.aa()->objects_order_held);
    aa_session_free(s);
  }
}

// Verify that a commit whose sm_commit() fails, with a role and an entry
// both changed, changes neither, and says a conflict only for one of sm's.
// 1. Change a role and revoke a privilege; fail sm_commit() by an I/O
//    error: AA_ERR_SM. Neither change is in memory or in pg_global, and no
//    session is told that one is.
// 2. Do it again with SM_ERR_UPDATED: AA_ERR_CONFLICT.
// 3. Do it again with no failure, in the same session: both changes are.
TEST_CASE("faults: a commit of a role and an entry fails at sm_commit") {
  home_t h;
  begin_round(h.aa(), ROUND_OID);
  aa_session_t *s = aa_session_new(h.aa());
  aa_session_t *other = aa_session_new(h.aa());
  aa_moved_t moved;
  const std::string state = dump(h.aa());

  (void)aa_roles_moved(other);
  (void)aa_objects_moved(other, 1, &moved);
  for (int errnum : {(int)SM_ERR_IO, (int)SM_ERR_UPDATED, 0}) {
    CAPTURE(errnum);
    change_roles(s, ROUND_OID);
    change_objects(s);
    if (0 == errnum)
      break;
    // 1. and 2.
    sm_wrap.errnum = errnum;
    sm_wrap.fail_name = "sm_commit";
    CHECK(-1 == aa_commit(s));
    sm_wrap.errnum = SM_ERR_IO;
    CHECK((SM_ERR_UPDATED == errnum ? AA_ERR_CONFLICT : AA_ERR_SM) ==
          aa_errnum());
    CHECK(0 == aa_abort(s));
    CHECK(state == dump(h.aa()));
    CHECK(state == dump_stored(h.sm()));
    CHECK(!aa_roles_moved(other));
    CHECK(!aa_objects_moved(other, 1, &moved));
  }

  // 3.
  CHECK(0 == aa_commit(s));
  CHECK(0 == aa_post_commit(s));
  CHECK(aa_roles_moved(other));
  CHECK(aa_objects_moved(other, 1, &moved));
  CHECK(5 == find_role(*aa_roles(h.aa()), "r16401")->rolconnlimit);
  CHECK(AA_SELECT == aa_object_mask(h.aa(), NULL, 1, 20001, AA_CLASS_RELATION,
                                    Q, AA_SELECT | AA_UPDATE));
  aa_session_free(s);
  aa_session_free(other);
}

// Verify that a load and a draw of an oid in which a call of sm fails fail,
// and work the next time.
// 1. Load pg_global with the first call of sm failing, then the next, until
//    a load makes fewer: each fails with AA_ERR_SM, and the last succeeds.
// 2. Fail the open of pg_global for an oid, then the draw: each fails, and
//    the next draw gives one.
TEST_CASE("faults: each call of a load and of a new oid fails") {
  home_t h;
  aa_env_t *env = NULL;
  aa_oid_t oid = 0;
  int k = 1;

  // 1.
  begin_round(h.aa(), ROUND_OID);
  for (;; k++) {
    sm_wrap.calls = 0;
    sm_wrap.fail_at = k;
    if (0 == aa_load(h.sm(), &env))
      break;
    CAPTURE(k);
    CAPTURE(sm_wrap.failed);
    CHECK(AA_ERR_SM == aa_errnum());
    CHECK(0 == sm_wrap.fail_at);
    REQUIRE(k < 10000);
  }
  // The load that succeeds is the one that the failure is past.
  CHECK(k == sm_wrap.calls + 1);
  sm_wrap.fail_at = 0;
  CHECK(20 < k);
  CHECK(dump(h.aa()) == dump(env));
  aa_close(env);

  // 2.
  aa_session_t *s = aa_session_new(h.aa());
  for (const char *name : {"sm_opendb", "sm_nextseq"}) {
    CAPTURE(name);
    sm_wrap.fail_name = name;
    CHECK(-1 == aa_new_oid(s, &oid));
    CHECK(AA_ERR_SM == aa_errnum());
  }
  CHECK(0 == aa_new_oid(s, &oid));
  CHECK(AA_FIRST_NORMAL_OID <= oid);
  aa_session_free(s);
}
