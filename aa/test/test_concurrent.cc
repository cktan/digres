/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_concurrent.cc -- many threads that change roles, memberships, owners
 * and ACLs at once, against a model to which each commit's changes are
 * applied in the order of the commits (AA_DESIGN.md section 5).
 */
#include "doctest.h"

#include "home.h"
#include "sm_wrap.h"

#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#define THREADS 4
#define ROUNDS 5
#define TRANSACTIONS 250 /* of a thread, in a round */
#define OBJECTS 12       /* few, so that transactions meet */
#define MAX_ROLES 16     /* past it, a transaction drops a role */

/* What pg_global is to hold: changed under mutex, as each commit is made. */
struct model_t {
  std::mutex mutex;
  std::map<aa_oid_t, aa_role_t> roles;
  std::map<aa_oid_t, aa_member_t> members;
  std::map<aa_key_t, aa_object_t> objects;
};

/* A change, said as what it does to what is there, so that a change lost
 * to another's shows in the model. */
typedef std::function<void(model_t &)> op_fn;

/* The model as text, as dump() writes aa's state. */
static std::string dump(const model_t &model) {
  aa_roles_t roles;
  aa_objects_t objects;
  aa_entry_changes_t all;

  for (const auto &[oid, r] : model.roles)
    roles.roles.push_back(r);
  for (const auto &[oid, m] : model.members)
    roles.members.push_back(m);
  for (const auto &[key, o] : model.objects)
    all[key] = &o;
  objects.apply(all);
  return dump(roles, objects);
}

/* Give the role roleid the privilege priv on o, or take it if it has it. */
static void toggle(aa_object_t *o, aa_oid_t roleid, uint64_t priv) {
  std::vector<aa_acl_item_t> items = aa_acl_items(o->acl), out;
  bool found = false;

  for (aa_acl_item_t i : items) {
    if (i.grantee == roleid) {
      found = true;
      i.privs ^= priv;
    }
    if (0 != i.privs)
      out.push_back(i);
  }
  if (!found)
    out.push_back({roleid, AA_BOOTSTRAP_SUPERUSER, priv});
  o->has_acl = true;
  o->acl = aa_acl_text(out);
}

/* Take the role roleid off of o, as DROP OWNED does. */
static void strip(aa_object_t *o, aa_oid_t roleid) {
  std::vector<aa_acl_item_t> out;

  if (o->owner == roleid)
    o->owner = AA_BOOTSTRAP_SUPERUSER;
  if (!o->has_acl)
    return;
  for (const aa_acl_item_t &i : aa_acl_items(o->acl))
    if (i.grantee != roleid)
      out.push_back(i);
  o->acl = aa_acl_text(out);
}

/* One thread's session, and the transaction it is in. */
class worker_t {
public:
  worker_t(aa_env_t *env, model_t *model, uint32_t seed)
      : m_env(env), m_model(model), m_rng(seed),
        m_session(aa_session_new(env)) {}
  ~worker_t() { aa_session_free(m_session); }

  aa_session_t *session() { return m_session; }

  /* Run n transactions. */
  void run(int n) {
    for (int i = 0; i < n; i++)
      transaction();
  }

  /* What the thread did, read after it ends. */
  int commits = 0, conflicts = 0, undone = 0, drops = 0;
  /* The first error that is no conflict; empty for none. */
  std::string failure;

private:
  /* A number from 0 to n - 1. */
  size_t pick(size_t n) { return m_rng() % n; }

  /* The oid of a role that the session sees and the tests made, or the
   * bootstrap superuser's if there is none. */
  aa_oid_t pick_role() {
    std::vector<aa_oid_t> made;

    // Held, as the snapshot goes with the last who holds it.
    const std::shared_ptr<const aa_roles_t> all = aa_session_roles(m_session);
    for (const aa_role_t &r : all->roles)
      if (AA_FIRST_NORMAL_OID <= r.oid)
        made.push_back(r.oid);
    return made.empty() ? AA_BOOTSTRAP_SUPERUSER : made[pick(made.size())];
  }

  /* Change the entry of key by change, here and, at the commit, in the
   * model: a new one of the owner AA_BOOTSTRAP_SUPERUSER if it has none. */
  int change_object(aa_key_t key, std::function<void(aa_object_t *)> change) {
    aa_object_t fresh, o;

    fresh.dbid = key.first;
    fresh.objid = key.second;
    fresh.classid = AA_CLASS_RELATION;
    fresh.owner = AA_BOOTSTRAP_SUPERUSER;
    if (0 != aa_object_settled(m_session))
      return -1;
    if (!aa_find_object({m_env, m_session}, key, o))
      o = fresh;
    change(&o);
    // Leave time for another's commit between the read and the change.
    std::this_thread::yield();
    aa_set_object(m_session, m_level, o);
    m_object_ops.push_back([=](model_t &m) {
      change(&m.objects.try_emplace(key, fresh).first->second);
    });
    return 0;
  }

  /* Change a privilege, the owner, or that there is an entry, at random. */
  int change_any_object() {
    // Neighbors of one page, and of another.
    const aa_key_t key(1, 20000 + 300 * pick(2) + pick(OBJECTS / 2));
    const aa_oid_t roleid = pick_role();
    const uint64_t priv = 1ULL << pick(4);
    const size_t what = pick(10);

    if (0 == what) {
      aa_object_t o;
      if (!aa_find_object({m_env, m_session}, key, o))
        return 0;
      aa_forget_object(m_session, m_level, key);
      m_object_ops.push_back([=](model_t &m) { m.objects.erase(key); });
      return 0;
    }
    if (3 > what)
      return change_object(key, [=](aa_object_t *o) { o->owner = roleid; });
    return change_object(key, [=](aa_object_t *o) { toggle(o, roleid, priv); });
  }

  /* Make a role. */
  int make_role() {
    aa_role_t r;

    if (0 != aa_new_oid(m_session, r.oid))
      return -1;
    r.rolname = "r" + std::to_string(r.oid);
    r.rolconnlimit = 0;
    aa_put_role(m_session, m_level, r);
    m_role_ops.push_back([=](model_t &m) { m.roles[r.oid] = r; });
    return 0;
  }

  /* Add 1 to a role's limit. */
  int alter_role() {
    const aa_oid_t oid = pick_role();

    const std::shared_ptr<const aa_roles_t> all = aa_session_roles(m_session);
    for (const aa_role_t &r : all->roles)
      if (r.oid == oid) {
        const aa_role_t old = r;
        aa_role_t now = old;
        now.rolconnlimit++;
        // As the hash of a password does, leave time for another's commit.
        std::this_thread::yield();
        if (0 != aa_replace_role(m_session, m_level, old, now))
          return -1;
        break;
      }
    m_role_ops.push_back([=](model_t &m) { m.roles[oid].rolconnlimit++; });
    return 0;
  }

  /* Make a role a member of another; or, if it is, change ADMIN or end it. */
  int change_member() {
    const aa_oid_t roleid = pick_role(), member = pick_role();
    aa_member_t m;

    if (roleid == member)
      return 0;
    const std::shared_ptr<const aa_roles_t> all = aa_session_roles(m_session);
    for (const aa_member_t &old : all->members) {
      if (old.roleid != roleid || old.member != member)
        continue;
      m = old;
      if (0 == pick(2)) {
        aa_delete_member(m_session, m_level, m.oid);
        m_role_ops.push_back([=](model_t &mo) { mo.members.erase(m.oid); });
        return 0;
      }
      aa_member_t now = m;
      now.admin_option = !now.admin_option;
      std::this_thread::yield();
      if (0 != aa_replace_member(m_session, m_level, m, now))
        return -1;
      m_role_ops.push_back(
          [=](model_t &mo) { mo.members[m.oid].admin_option ^= true; });
      return 0;
    }
    if (0 != aa_new_oid(m_session, m.oid))
      return -1;
    m.roleid = roleid;
    m.member = member;
    m.grantor = AA_BOOTSTRAP_SUPERUSER;
    m.inherit_option = 0 == pick(2);
    aa_put_member(m_session, m_level, m);
    m_role_ops.push_back([=](model_t &mo) { mo.members[m.oid] = m; });
    return 0;
  }

  /*
   * Drop a role that nothing depends on; of one that something does, drop
   * what it owns and is granted, and its memberships.
   */
  int drop_role() {
    const aa_oid_t oid = pick_role();
    std::vector<aa_object_t> dependents;
    bool depends;

    if (AA_BOOTSTRAP_SUPERUSER == oid)
      return 0;
    if (0 != aa_object_settled(m_session))
      return -1;
    aa_objects_of({m_env, m_session}, oid, &dependents, &dependents);
    depends = !dependents.empty();
    for (const aa_object_t &o : dependents)
      if (0 != change_object(aa_key_t(o.dbid, o.objid),
                             [=](aa_object_t *e) { strip(e, oid); }))
        return -1;
    const std::shared_ptr<const aa_roles_t> roles = aa_session_roles(m_session);
    std::vector<aa_oid_t> gone;
    for (const aa_member_t &m : roles->members)
      if (m.roleid == oid || m.member == oid)
        gone.push_back(m.oid);
    for (aa_oid_t m : gone) {
      aa_delete_member(m_session, m_level, m);
      m_role_ops.push_back([=](model_t &mo) { mo.members.erase(m); });
    }
    if (!depends && gone.empty()) {
      aa_delete_role(m_session, m_level, oid);
      m_role_ops.push_back([=](model_t &m) { m.roles.erase(oid); });
      m_drops = true;
    }
    return 0;
  }

  /* One change at random, at m_level. */
  int change() {
    switch (pick(6)) {
    case 0:
      return alter_role();
    case 1:
      return change_member();
    case 2:
      return make_role();
    default:
      return change_any_object();
    }
  }

  /* Apply ops to the model, in the sm_commit() that makes them. */
  void apply(std::vector<op_fn> *ops) {
    std::lock_guard<std::mutex> lock(m_model->mutex);

    for (const op_fn &op : *ops)
      op(*m_model);
    ops->clear();
  }

  /* Keep what, if it is the first failure. */
  void fail(const std::string &what) {
    if (failure.empty())
      failure = what;
  }

  /* Count aa's error, after which the transaction aborts. */
  void failed() {
    if (AA_ERR_CONFLICT == aa_errnum())
      conflicts++;
    else
      fail(aa_errmsg());
  }

  /* Abort: what the transaction did not commit is no op of the model. */
  void abort() {
    sm_wrap.on_commit = nullptr;
    if (0 != aa_abort(m_session))
      fail(aa_errmsg());
    m_role_ops.clear();
    m_object_ops.clear();
  }

  /*
   * One transaction.
   * 1. Drop a role, if there are many; or make 1 to 3 changes, of which a
   *    subtransaction makes some, and may abort.
   * 2. In 1 of 10, abort.
   * 3. Call aa_commit(), whose sm_commit() commits the changes of roles.
   * 4. In 1 of 10, abort, as where the database's commit fails: the
   *    changes of roles stand.
   * 5. Call aa_post_commit(), whose sm_commit() commits those of entries.
   */
  void transaction() {
    int rc = 0;

    // 1.
    m_level = 1;
    m_drops = false;
    if (MAX_ROLES < aa_session_roles(m_session)->roles.size() - m_predefined) {
      rc = drop_role();
    } else {
      for (size_t n = 1 + pick(3); 0 == rc && 0 < n; n--) {
        if (0 != pick(4)) {
          rc = change();
          continue;
        }
        const size_t roles = m_role_ops.size(), objects = m_object_ops.size();
        m_level = 2;
        rc = change();
        m_level = 1;
        if (0 != rc)
          break;
        if (0 == pick(2)) {
          aa_subcommit(m_session, 2);
        } else {
          aa_subabort(m_session, 2);
          m_role_ops.resize(roles);
          m_object_ops.resize(objects);
        }
      }
    }
    if (0 != rc) {
      failed();
      abort();
      return;
    }
    // 2.
    if (0 == pick(10)) {
      abort();
      return;
    }
    // 3.
    sm_wrap.on_commit = [this] { apply(&m_role_ops); };
    if (0 != aa_commit(m_session)) {
      failed();
      abort();
      return;
    }
    drops += m_drops;
    // 4.
    if (0 == pick(10)) {
      undone++;
      abort();
      return;
    }
    // 5.
    sm_wrap.on_commit = [this] { apply(&m_object_ops); };
    if (0 != aa_post_commit(m_session))
      fail(aa_errmsg());
    sm_wrap.on_commit = nullptr;
    // An entry that a commit changes is always written.
    if (!m_role_ops.empty() || !m_object_ops.empty())
      fail("a change was not written");
    commits++;
  }

  aa_env_t *m_env;
  model_t *m_model;
  std::mt19937 m_rng;
  aa_session_t *m_session;
  const size_t m_predefined = aa_roles(m_env)->roles.size();
  int m_level = 1;
  bool m_drops = false; /* the transaction drops a role */
  std::vector<op_fn> m_role_ops, m_object_ops;
};

// Verify that transactions of many threads at once leave what the same
// commits leave one after another, in the order of the commits.
// 1. Take the state of a new pg_global as the model.
// 2. In each of 4 threads, run 250 transactions that change roles,
//    memberships, owners and ACLs at random, each change a step from what
//    it read, such as "add 1 to the limit". Some transactions or their
//    subtransactions abort, before or after aa_commit().
// 3. In each sm_commit(), apply the steps that it commits to the model.
// 4. Confirm that the state in memory, and pg_global read anew, are the
//    model; that no entry and no membership names a role that is gone; and
//    that each session's cached masks are those computed anew.
// 5. Do it in 5 rounds, with the same sessions; then restart, and confirm
//    that the state is the model's.
TEST_CASE("concurrent: random commits are as in their order") {
  home_t h;
  model_t model;

  // 1.
  const std::shared_ptr<const aa_roles_t> first = aa_roles(h.aa());
  for (const aa_role_t &r : first->roles)
    model.roles[r.oid] = r;
  for (const aa_member_t &m : first->members)
    model.members[m.oid] = m;
  {
    std::vector<std::unique_ptr<worker_t>> workers;
    for (uint32_t i = 0; i < THREADS; i++)
      workers.push_back(std::make_unique<worker_t>(h.aa(), &model, 815 + i));

    for (int round = 0; round < ROUNDS; round++) {
      CAPTURE(round);
      // 2. and 3.
      std::vector<std::thread> threads;
      for (auto &w : workers)
        threads.emplace_back([&w] { w->run(TRANSACTIONS); });
      for (std::thread &t : threads)
        t.join();

      // 4.
      const std::string want = dump(model);
      REQUIRE(want == dump(h.aa()));
      REQUIRE(want == dump_stored(h.sm()));
      int dangling = 0, stale = 0;
      for (const auto &[oid, m] : model.members)
        dangling += !model.roles.count(m.roleid) + !model.roles.count(m.member);
      for (const auto &[key, o] : model.objects) {
        dangling += !model.roles.count(o.owner);
        for (const aa_acl_item_t &i : aa_acl_items(o.acl))
          dangling += !model.roles.count(i.grantee);
        for (const auto &[oid, r] : model.roles)
          for (auto &w : workers)
            stale += aa_object_mask({h.aa(), w->session(), 1}, o.objid,
                                    AA_CLASS_RELATION, oid, ~0ULL) !=
                     aa_object_mask({h.aa(), NULL, 1}, o.objid,
                                    AA_CLASS_RELATION, oid, ~0ULL);
      }
      CHECK(0 == dangling);
      CHECK(0 == stale);
    }
    int commits = 0, conflicts = 0, undone = 0, drops = 0;
    for (auto &w : workers) {
      CHECK("" == w->failure);
      commits += w->commits;
      conflicts += w->conflicts;
      undone += w->undone;
      drops += w->drops;
    }
    MESSAGE("commits " << commits << ", conflicts " << conflicts << ", undone "
                       << undone << ", roles dropped " << drops);
    CHECK(0 < commits);
    CHECK(0 < undone);
    CHECK(0 < drops);
  }

  // 5.
  h.restart();
  CHECK(dump(model) == dump(h.aa()));
}
