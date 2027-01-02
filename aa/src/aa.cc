/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * aa.cc -- the process's state and a session's: pg_global as last
 * committed, which every session reads, and each session's changes to
 * it, with the protocol that commits them (ROLE.md section 3).
 *
 * The protocol, from the load to a session's commit:
 * 1. aa_load() reads every role, membership and object's entry once,
 *    into snapshots the sessions share. A lookup reads a snapshot, and
 *    no transaction of pg_global's.
 * 2. A session's role DDL changes a copy of the roles' snapshot, which
 *    the session alone sees.
 * 3. At aa_commit(), before the database's commit, the session writes
 *    what it changed, in one transaction of pg_global's, and replaces
 *    the snapshot. A row another session changed meanwhile fails the
 *    commit, rather than lose that change. Objects' entries that are to
 *    grant less are written here too, granting only what they grant
 *    before and after.
 *    Those are published at once, and aa_abort() takes them back.
 * 4. After the database's commit, aa_post_commit() writes the objects'
 *    entries.
 */
#include <assert.h>

#include <algorithm>
#include <optional>

#include "aa_internal.h"

/* How many of the objects changed lately aa_env_t keeps. */
#define CHANGED_KEPT 4096

/* An entry's state before the database's commit, and what it is until. */
struct intermediate_t {
  aa_key_t key;
  aa_object_t base;
  aa_object_t middle;
  bool base_present = true; /* false: base is what no entry means */
};

/*
 * Read pg_global into a state every session shares, once, at the start:
 * AA_ERR_NODB if the home directory has none, AA_ERR_NOTABLE if it lacks
 * one of its tables.
 */
int aa_load(sm_env_t *env, aa_env_t **out) {
  session_guard_t guard;
  auto roles = std::make_shared<aa_roles_t>();
  auto objects = std::make_shared<aa_objects_t>();
  uint64_t dbid;
  aa_env_t *e;

  if (0 != sm_dbid(env, AA_DBNAME, &dbid)) {
    if (SM_ERR_NOTFOUND == sm_errnum())
      return aa_seterr(AA_ERR_NODB, "data directory has no database \"%s\"",
                       AA_DBNAME);
    return aa_sm_failed("look up the database");
  }
  if (0 != sm_opendb(env, AA_DBNAME, NULL, &guard.session))
    return aa_sm_failed("open the database");
  if (0 != aa_store_read_roles(guard.session, roles.get()) ||
      0 != aa_store_read_objects(guard.session, objects.get()))
    return -1;
  e = new aa_env_t();
  e->env = env;
  e->roles.store(roles, std::memory_order_relaxed);
  e->objects.store(objects, std::memory_order_relaxed);
  *out = e;
  return 0;
}

/* Free what aa_load() read: at the end, once no session uses it. */
void aa_close(aa_env_t *env) { delete env; }

/* The roles as last committed. */
std::shared_ptr<const aa_roles_t> aa_roles(aa_env_t *env) {
  /* The snapshot is replaced as a whole; loaded without the lock. */
  return env->roles.load(std::memory_order_acquire);
}

/* The objects' entries as last committed. */
std::shared_ptr<const aa_objects_t> aa_objects(aa_env_t *env) {
  return env->objects.load(std::memory_order_acquire);
}

/*
 * A session's state: its epochs 0, so its first aa_roles_moved() and
 * aa_objects_moved() report what it may have cached before it.
 */
aa_session_t *aa_session_new(aa_env_t *env) {
  aa_session_t *s = new aa_session_t();

  s->env = env;
  return s;
}

/*
 * Wait until no session holds the objects' commit order, with lock, which
 * is of env->objects_order_mutex, held on return. An interrupt that stops
 * the caller's work ends the wait, with AA_ERR_INTERRUPTED: the holder's
 * commit may take long, or hang.
 */
static int wait_objects_order(aa_env_t *env,
                              std::unique_lock<std::mutex> *lock) {
  auto free = [](void *arg) {
    return !static_cast<aa_env_t *>(arg)->objects_order_held;
  };

  if (SM_WAIT_DONE !=
      sm_wait_work(lock, &env->objects_order_cv, free, env, SM_FOREVER))
    return aa_seterr(AA_ERR_INTERRUPTED,
                     "The wait for another session's commit of owners and "
                     "ACLs was interrupted.");
  return 0;
}

/* Take the objects' commit order for the session, waiting for it. */
static int take_objects_order(aa_session_t *s) {
  std::unique_lock<std::mutex> lock(s->env->objects_order_mutex);

  if (0 != wait_objects_order(s->env, &lock))
    return -1;
  s->env->objects_order_held = true;
  s->objects_committing = true;
  return 0;
}

/* Let go of the objects' commit order, if the session holds it. */
static void release_objects_order(aa_session_t *s) {
  if (s->objects_committing) {
    s->objects_committing = false;
    std::lock_guard<std::mutex> lock(s->env->objects_order_mutex);
    s->env->objects_order_held = false;
    // All: a waiter that only reads takes no order, and wakes no other.
    s->env->objects_order_cv.notify_all();
  }
}

/* Free a session's state, and close its sm session on pg_global. */
void aa_session_free(aa_session_t *s) {
  if (NULL == s)
    return;
  // A commit left unfinished would hold every later one.
  release_objects_order(s);
  sm_closedb(s->session);
  delete s;
}

/*
 * The roles as the session sees them: with its transaction's own
 * changes, else as last committed.
 */
std::shared_ptr<const aa_roles_t> aa_session_roles(aa_session_t *s) {
  if (nullptr != s->working)
    return s->working;
  return aa_roles(s->env);
}

/* The session's sm session on pg_global, opened at its first need. */
static int write_session(aa_session_t *s, sm_session_t **out) {
  /* For as long as the session lasts: it hands out oids, and commits.
   * Kept after one GRANT too: to close it would cost the next one. */
  if (NULL == s->session &&
      0 != sm_opendb(s->env->env, AA_DBNAME, NULL, &s->session))
    return aa_sm_failed("open the database");
  *out = s->session;
  return 0;
}

/* A new oid for a role or a membership, from pg_global's sequence. */
int aa_new_oid(aa_session_t *s, aa_oid_t &out) {
  sm_session_t *session;
  uint64_t oid;

  if (0 != write_session(s, &session))
    return -1;
  if (0 != sm_nextseq(session, "role_oid", &oid))
    return aa_sm_failed("draw an oid");
  if (oid > UINT32_MAX)
    return aa_seterr(AA_ERR_LIMIT, "no role oid is left");
  out = (aa_oid_t)oid;
  return 0;
}

/*
 * Assert that a change, or the end of a subtransaction, at level is not
 * above a change the session has: a subtransaction that ended gave its
 * changes its parent's level or dropped them, so a deeper one means that
 * the host's level is wrong, and an abort would undo too much or too little.
 */
static void check_level([[maybe_unused]] const aa_session_t *s,
                        [[maybe_unused]] int level) {
  assert(s->changes.empty() || s->changes.back().level <= level);
  assert(s->dropped_dbs.empty() || s->dropped_dbs.back().level <= level);
  assert(s->temp_undo.empty() || s->temp_undo.back().level <= level);
  assert(s->role_undo.empty() || s->role_undo.back().level <= level);
}

/*
 * The session's working copy of the roles, to change: made from the
 * snapshot at its first change in the transaction.
 */
static aa_roles_t &working(aa_session_t *s) {
  s->version++;
  s->roles_version++;
  if (nullptr == s->working) {
    s->base = aa_roles(s->env);
    s->working = std::make_shared<aa_roles_t>(*s->base);
  }
  return *s->working;
}

/* Put row in rows by its oid, replacing one with that oid, in oid order. */
template <typename T> static void put_by_oid(std::vector<T> &rows, T row) {
  auto it =
      std::lower_bound(rows.begin(), rows.end(), row.oid,
                       [](const T &r, aa_oid_t oid) { return r.oid < oid; });

  if (rows.end() != it && it->oid == row.oid)
    *it = std::move(row);
  else
    rows.insert(it, std::move(row));
}

/* Remove the row with oid from rows, if there is one. */
template <typename T>
static void delete_by_oid(std::vector<T> &rows, aa_oid_t oid) {
  rows.erase(std::remove_if(rows.begin(), rows.end(),
                            [oid](const T &r) { return r.oid == oid; }),
             rows.end());
}

/*
 * Keep the row oid of the working roles' table rows, or that there is
 * none, to put back if the subtransaction at level aborts.
 */
template <typename T>
static void keep_row(aa_session_t *s, int level,
                     std::vector<T> aa_roles_t::*rows, aa_oid_t oid) {
  std::optional<T> old;

  check_level(s, level);
  for (const T &r : working(s).*rows)
    if (r.oid == oid)
      old = r;
  s->role_undo.push_back({level, [rows, oid, old](aa_session_t *ss) {
                            std::vector<T> &to = (*ss->working).*rows;
                            if (old)
                              put_by_oid(to, *old);
                            else
                              delete_by_oid(to, oid);
                          }});
}

/* Add or replace a role, in the session's transaction. */
void aa_put_role(aa_session_t *s, int level, const aa_role_t &role) {
  keep_row(s, level, &aa_roles_t::roles, role.oid);
  put_by_oid(working(s).roles, role);
}

/*
 * Replace old with row in the working roles' table rows, by put(), if the
 * table still has old. The copy is made first, so that what is compared is
 * what the commit writes over.
 */
template <typename T, typename F>
static int replace_row(aa_session_t *s, std::vector<T> aa_roles_t::*rows,
                       const T &old, bool (*same)(const T &, const T &),
                       F put) {
  for (const T &now : working(s).*rows)
    if (same(now, old)) {
      put();
      return 0;
    }
  return aa_seterr(AA_ERR_CONFLICT,
                   "Another session changed a role or a membership since "
                   "this one read it.");
}

/* Replace the role old, as the caller read it; see aa.h. */
int aa_replace_role(aa_session_t *s, int level, const aa_role_t &old,
                    const aa_role_t &role) {
  return replace_row(s, &aa_roles_t::roles, old, aa_same_role,
                     [&] { aa_put_role(s, level, role); });
}

/* Remove the role oid, in the session's transaction. */
void aa_delete_role(aa_session_t *s, int level, aa_oid_t oid) {
  /* The row first: its undo runs after that of the epoch below. */
  keep_row(s, level, &aa_roles_t::roles, oid);
  auto had = s->drop_epochs.find(oid);
  std::optional<uint64_t> epoch;
  if (s->drop_epochs.end() != had)
    epoch = had->second;
  s->role_undo.push_back({level, [oid, epoch](aa_session_t *ss) {
                            if (epoch)
                              ss->drop_epochs[oid] = *epoch;
                            else
                              ss->drop_epochs.erase(oid);
                          }});
  /* What another commits after this epoch, the caller's check missed. */
  s->drop_epochs[oid] =
      s->settled ? s->settled_epoch : s->env->objects_epoch.load();
  delete_by_oid(working(s).roles, oid);
}

/* Add or replace a membership, in the session's transaction. */
void aa_put_member(aa_session_t *s, int level, const aa_member_t &member) {
  keep_row(s, level, &aa_roles_t::members, member.oid);
  put_by_oid(working(s).members, member);
}

/* Replace the membership old, as the caller read it; see aa.h. */
int aa_replace_member(aa_session_t *s, int level, const aa_member_t &old,
                      const aa_member_t &member) {
  return replace_row(s, &aa_roles_t::members, old, aa_same_member,
                     [&] { aa_put_member(s, level, member); });
}

/* Remove the membership oid, in the session's transaction. */
void aa_delete_member(aa_session_t *s, int level, aa_oid_t oid) {
  keep_row(s, level, &aa_roles_t::members, oid);
  delete_by_oid(working(s).members, oid);
}

/*
 * The entry of the object key as the view sees it, into out: false if it
 * has none.
 * 1. A temporary object of the session's.
 * 2. The last change the session's transaction made to the entry.
 * 3. The entry as last committed.
 */
bool aa_find_object(const aa_view_t &v, const aa_key_t &key, aa_object_t &out) {
  const aa_session_t *s = v.session;
  std::shared_ptr<const aa_objects_t> all;

  if (NULL == v.env)
    return false;
  if (NULL != s) {
    // 1.
    auto temp = s->temps.find(key);
    if (s->temps.end() != temp) {
      out = temp->second;
      return true;
    }
    // 2.
    for (auto it = s->changes.rbegin(); s->changes.rend() != it; ++it)
      if (it->key == key) {
        if (!it->present)
          return false;
        out = it->object;
        return true;
      }
  }
  // 3.
  all = aa_objects(v.env);
  const aa_object_t *found = all->find(key);
  if (NULL == found)
    return false;
  out = *found;
  return true;
}

/*
 * The objects epoch a change of the entry key is based on: that of the
 * transaction's first change of it, whose read it built on; else, if
 * fresh, the one the session's reads are as of (aa_object_settled()).
 * Without a settled read, or for a change that reads nothing, the epoch
 * now.
 */
static uint64_t base_epoch_of(aa_session_t *s, const aa_key_t &key,
                              bool fresh) {
  for (const aa_change_t &c : s->changes)
    if (c.key == key)
      return c.base_epoch;
  return fresh && s->settled ? s->settled_epoch : s->env->objects_epoch.load();
}

/* Keep the temporary object key's entry, or none, to put back at level. */
static void keep_temp(aa_session_t *s, int level, const aa_key_t &key) {
  auto had = s->temps.find(key);

  s->temp_undo.push_back({level, key,
                          s->temps.end() == had
                              ? std::nullopt
                              : std::optional<aa_object_t>(had->second)});
}

/*
 * Put back the temporary objects' entries the subtransactions at level and
 * deeper changed, the last change first.
 */
static void undo_temp(aa_session_t *s, int level) {
  while (!s->temp_undo.empty() && s->temp_undo.back().level >= level) {
    const aa_temp_undo_t &u = s->temp_undo.back();
    if (u.old)
      s->temps[u.key] = *u.old;
    else
      s->temps.erase(u.key);
    s->temp_undo.pop_back();
  }
}

/* Make object the entry of its key, at the subtransaction's level. */
void aa_set_object(aa_session_t *s, int level, const aa_object_t &object) {
  aa_key_t key(object.dbid, object.objid);

  check_level(s, level);
  s->version++;
  if (object.temp) {
    keep_temp(s, level, key);
    s->temps[key] = object;
    return;
  }
  // It would be hidden by the temporary object's entry.
  assert(0 == s->temps.count(key));
  s->changes.push_back({level, key, true, object, base_epoch_of(s, key, true)});
}

/* Remove the entry of key, if it has one, at the subtransaction's level. */
void aa_forget_object(aa_session_t *s, int level, const aa_key_t &key) {
  aa_object_t object;

  check_level(s, level);
  if (!aa_find_object({s->env, s}, key, object))
    return;
  s->version++;
  if (object.temp) {
    keep_temp(s, level, key);
    s->temps.erase(key);
    return;
  }
  s->changes.push_back(
      {level, key, false, object, base_epoch_of(s, key, false)});
}

/* The database dbid goes: every entry of its with it, after the commit. */
void aa_forget_database(aa_session_t *s, int level, uint64_t dbid) {
  check_level(s, level);
  s->dropped_dbs.push_back({level, dbid});
}

/*
 * Whether the entry o's ACL names the role roleid, other than as its
 * owner: PostgreSQL records no dependency of an ACL on its object's
 * owner (updateAclDependencies()).
 */
static bool acl_names(const aa_object_t &o, aa_oid_t roleid) {
  if (!o.has_acl || o.owner == roleid)
    return false;
  for (const aa_acl_item_t &i : aa_acl_items(o.acl))
    if (i.grantee == roleid || i.grantor == roleid)
      return true;
  return false;
}

/*
 * The entries, as the session sees them, of the objects roleid owns,
 * into *owned, and of those whose ACL names it, into *granted, if not
 * NULL: of every database, a database's own among them (objid 0).
 */
void aa_objects_of(const aa_view_t &v, aa_oid_t roleid,
                   std::vector<aa_object_t> *owned,
                   std::vector<aa_object_t> *granted) {
  aa_objects_t all = *aa_objects(v.env);

  if (NULL != v.session) {
    aa_entry_changes_t changes;
    // In order, so the last change of an entry stands.
    for (const aa_change_t &c : v.session->changes)
      changes[c.key] = c.present ? &c.object : NULL;
    all.apply(changes);
  }
  all.each([&](const aa_object_t &o) {
    if (NULL != owned && o.owner == roleid)
      owned->push_back(o);
    if (NULL != granted && acl_names(o, roleid))
      granted->push_back(o);
  });
}

/* A subtransaction at level commits: its changes are its parent's. */
void aa_subcommit(aa_session_t *s, int level) {
  check_level(s, level);
  for (aa_change_t &c : s->changes)
    if (c.level >= level)
      c.level = level - 1;
  for (aa_dropped_db_t &d : s->dropped_dbs)
    if (d.level >= level)
      d.level = level - 1;
  for (aa_temp_undo_t &u : s->temp_undo)
    if (u.level >= level)
      u.level = level - 1;
  for (aa_role_undo_t &u : s->role_undo)
    if (u.level >= level)
      u.level = level - 1;
}

/* A subtransaction at level aborts: its changes, the last made, go. */
void aa_subabort(aa_session_t *s, int level) {
  s->version++;
  while (!s->changes.empty() && s->changes.back().level >= level)
    s->changes.pop_back();
  while (!s->dropped_dbs.empty() && s->dropped_dbs.back().level >= level)
    s->dropped_dbs.pop_back();
  undo_temp(s, level);
  while (!s->role_undo.empty() && s->role_undo.back().level >= level) {
    s->roles_version++;
    s->role_undo.back().undo(s);
    s->role_undo.pop_back();
  }
  // With no role change left, the session reads the committed roles again.
  if (s->role_undo.empty()) {
    s->working.reset();
    s->base.reset();
  }
}

/* An entry's ACL items, or its owner's default ones if it keeps none. */
static std::vector<aa_acl_item_t> acl_or_default(const aa_object_t &o) {
  return o.has_acl ? aa_acl_items(o.acl) : aa_acl_default(o.classid, o.owner);
}

/* Whether two entries say the same: owner and ACL. */
static bool same_object(const aa_object_t &a, const aa_object_t &b) {
  return a.owner == b.owner && a.has_acl == b.has_acl &&
         (!a.has_acl || a.acl == b.acl);
}

/* The last change the session's transaction made to each entry. */
static std::map<aa_key_t, const aa_change_t *> last_changes(aa_session_t *s) {
  std::map<aa_key_t, const aa_change_t *> last;

  for (const aa_change_t &c : s->changes)
    last[c.key] = &c;
  return last;
}

/*
 * What an object with no entry is taken to be, as authorization takes it
 * (owner_and_acl()): its database's owner's, the bootstrap superuser's
 * for a database, with its owner's default ACL. Only for an object that
 * can exist with no entry -- a database, or one of the bootstrap's, below
 * AA_FIRST_NORMAL_OID -- in *out; false for one that is new, which grants
 * nothing before it is made.
 */
static bool implied(const aa_objects_t &all, aa_key_t key, aa_class_t classid,
                    aa_object_t *out) {
  if (0 != key.second && key.second >= AA_FIRST_NORMAL_OID)
    return false;
  aa_object_t o;
  o.dbid = key.first;
  o.objid = key.second;
  o.classid = classid;
  o.has_acl = false;
  const aa_object_t *db = all.find(aa_key_t(key.first, 0));
  o.owner = 0 == key.second || NULL == db ? AA_BOOTSTRAP_SUPERUSER : db->owner;
  *out = o;
  return true;
}

/*
 * The entries the session's transaction changes that grant less after
 * the database's commit than before it, in part: each as it is now
 * (base), and as it is to be until that commit (middle), granting what
 * both grant and no more -- the superuser its owner if the owner
 * changes, and of its ACL what both ACLs grant (aa_commit()).
 */
static std::vector<intermediate_t> intermediates(aa_session_t *s) {
  std::vector<intermediate_t> out;
  std::shared_ptr<const aa_objects_t> all;

  if (s->changes.empty())
    return out;
  all = aa_objects(s->env);
  for (const auto &[key, c] : last_changes(s)) {
    const aa_object_t *found = all->find(key);
    aa_object_t base, middle;
    bool present = NULL != found;

    if (!c->present)
      continue;
    if (present) {
      base = *found;
    } else if (!implied(*all, key, c->object.classid, &base)) {
      continue;
    }
    if (same_object(base, c->object))
      continue;
    middle = base;
    if (c->object.owner != middle.owner)
      middle.owner = AA_BOOTSTRAP_SUPERUSER;
    if (c->object.has_acl != middle.has_acl ||
        (middle.has_acl && c->object.acl != middle.acl)) {
      middle.has_acl = true;
      middle.acl = aa_acl_text(
          aa_acl_intersect(acl_or_default(base), acl_or_default(c->object)));
    }
    if (!same_object(middle, base))
      out.push_back({key, base, middle, present});
  }
  return out;
}

/*
 * Write to pg_object, by write(), in a transaction of pg_global's of its
 * own, the session's: all of it, or none.
 */
template <typename F> static int write_objects(aa_session_t *s, F write) {
  sm_session_t *session;
  sm_tbl_t *tbl;

  if (0 != write_session(s, &session))
    return -1;
  if (0 != sm_begin(session, SM_XCT_READ_COMMITTED, 0))
    return aa_sm_failed("begin a transaction");
  if (0 != aa_store_open_objects(session, &tbl)) {
    (void)sm_abort(session);
    return -1;
  }
  if (0 != write(tbl)) {
    sm_tbl_close(tbl);
    (void)sm_abort(session);
    return -1;
  }
  sm_tbl_close(tbl);
  if (0 != sm_commit(session)) {
    aa_sm_failed("commit");
    (void)sm_abort(session);
    return -1;
  }
  return 0;
}

/*
 * Write the session's role changes, and the entries that are to grant
 * less, as before (intermediates()), in one transaction of pg_global's.
 */
static int write_roles_and(aa_session_t *s, sm_session_t *session,
                           const std::vector<intermediate_t> &before) {
  sm_tbl_t *tbl;

  if (nullptr != s->working &&
      0 != aa_store_write_roles(session, *s->base, *s->working))
    return -1;
  if (before.empty())
    return 0;
  if (0 != aa_store_open_objects(session, &tbl))
    return -1;
  for (const intermediate_t &i : before)
    if (0 != aa_store_write_object(tbl, i.key, &i.middle)) {
      sm_tbl_close(tbl);
      return -1;
    }
  sm_tbl_close(tbl);
  return 0;
}

/* Publish what aa_commit() wrote, or, if undo, take it back; below. */
static void publish_written(aa_env_t *env,
                            const std::vector<aa_restore_t> &written,
                            bool undo);

/* Releases the session's hold on the objects' commit order at its scope's
 * end: aa_post_commit()'s or aa_abort()'s, however it returns. */
struct objects_order_release_t {
  aa_session_t *s;
  ~objects_order_release_t() { release_objects_order(s); }
};

/* Wait out another session's commit of objects in flight; see aa.h. */
int aa_object_settled(aa_session_t *s) {
  if (s->objects_committing)
    return 0;
  std::unique_lock<std::mutex> lock(s->env->objects_order_mutex);
  if (0 != wait_objects_order(s->env, &lock))
    return -1;
  // No commit is publishing, and none begins while the mutex is held: the
  // epoch is of a whole snapshot, which the reads after this one see, or a
  // newer one.
  s->settled_epoch = s->env->objects_epoch.load();
  s->settled = true;
  return 0;
}

/*
 * Whether an entry the session's transaction changes has changed since
 * the one the change is based on was read: another commit's, which the
 * session's would then overwrite. Called holding the objects' commit
 * order, so no commit publishes meanwhile.
 * 1. For each entry the transaction changes, take the epoch of its
 *    first change.
 * 2. If the log of changes lost an epoch after it, say changed: what
 *    was lost is not known.
 * 3. If the log has the entry at a later epoch, say changed.
 */
static bool objects_changed_since_read(aa_session_t *s) {
  std::map<aa_key_t, uint64_t> base;
  aa_env_t *env = s->env;

  for (const aa_change_t &c : s->changes)
    base.emplace(c.key, c.base_epoch);
  std::lock_guard<std::mutex> lock(env->mutex);
  for (const auto &[key, epoch] : base)
    if (env->changed_lost > epoch)
      return true;
  for (const aa_changed_t &c : env->changed) {
    auto it = base.find(c.key);
    if (base.end() != it && c.epoch > it->second)
      return true;
  }
  return false;
}

/* The roles the session's transaction drops. */
static std::vector<aa_oid_t> drops_of(const aa_session_t *s) {
  std::vector<aa_oid_t> out;
  std::unordered_set<aa_oid_t> left;

  if (nullptr == s->working)
    return out;
  for (const aa_role_t &r : s->working->roles)
    left.insert(r.oid);
  for (const aa_role_t &r : s->base->roles)
    if (0 == left.count(r.oid))
      out.push_back(r.oid);
  return out;
}

/*
 * Whether a change of the session's transaction names a role that another
 * session dropped: as an owner, in an ACL, or in a membership it adds or
 * changes. Called
 * holding the commit order of what it changes, so no drop commits
 * meanwhile.
 */
static bool names_dropped_role(aa_session_t *s) {
  std::lock_guard<std::mutex> lock(s->env->mutex);
  const std::unordered_set<aa_oid_t> &gone = s->env->dropped_roles;

  if (gone.empty())
    return false;
  for (const auto &[key, c] : last_changes(s)) {
    if (!c->present)
      continue;
    if (gone.count(c->object.owner))
      return true;
    if (c->object.has_acl)
      for (const aa_acl_item_t &i : aa_acl_items(c->object.acl))
        if (gone.count(i.grantee) || gone.count(i.grantor))
          return true;
  }
  if (nullptr == s->working)
    return false;
  /* Only what the transaction adds or changes: a row it only read may
   * name a role that another has since dropped, with the row. */
  std::map<aa_oid_t, const aa_member_t *> read;
  for (const aa_member_t &m : s->base->members)
    read[m.oid] = &m;
  for (const aa_member_t &m : s->working->members) {
    auto was = read.find(m.oid);
    if (read.end() != was && was->second->roleid == m.roleid &&
        was->second->member == m.member && was->second->grantor == m.grantor)
      continue;
    if (gone.count(m.roleid) || gone.count(m.member) || gone.count(m.grantor))
      return true;
  }
  return false;
}

/*
 * Whether a role the session drops is named by what another session
 * committed since this one checked what depends on it. Only those
 * commits are looked at: an older entry that still names the role is one
 * the check passed over, of an object that is gone. Called holding both
 * commit orders.
 * 1. Each membership the session does not remove, or that it never read,
 *    must not name the role.
 * 2. If the log of changes lost an epoch after the check, say named.
 * 3. No entry the log has at a later epoch may name the role.
 */
static bool drops_named_role(aa_session_t *s,
                             const std::vector<aa_oid_t> &drops) {
  std::shared_ptr<const aa_roles_t> now = aa_roles(s->env);
  std::unordered_set<aa_oid_t> gone(drops.begin(), drops.end());
  std::unordered_set<aa_oid_t> read;

  auto in_membership = [&](const aa_member_t &m) {
    return gone.count(m.roleid) || gone.count(m.member) ||
           gone.count(m.grantor);
  };
  for (const aa_member_t &m : s->working->members)
    if (in_membership(m))
      return true;
  for (const aa_member_t &m : s->base->members)
    read.insert(m.oid);
  for (const aa_member_t &m : now->members)
    if (0 == read.count(m.oid) && in_membership(m))
      return true;

  std::lock_guard<std::mutex> lock(s->env->mutex);
  std::shared_ptr<const aa_objects_t> all = aa_objects(s->env);
  for (aa_oid_t oid : drops) {
    uint64_t checked = s->drop_epochs[oid];

    if (s->env->changed_lost > checked)
      return true;
    for (const aa_changed_t &c : s->env->changed) {
      if (c.epoch <= checked)
        continue;
      const aa_object_t *found = all->find(c.key);
      if (NULL != found && (found->owner == oid || acl_names(*found, oid)))
        return true;
    }
  }
  return false;
}

/*
 * aa_commit()'s work: write the session's changes to pg_global.
 * 1. If objects' entries changed, or a role is dropped, take the objects'
 *    commit order, held to the end of aa_post_commit() or aa_abort().
 * 2. If another commit changed an entry since the transaction read it,
 *    fail with AA_ERR_CONFLICT, writing nothing.
 * 3. If the roles changed, take the role commits' order.
 * 4. If the transaction names a role that another commit dropped, or
 *    drops a role that another commit's entry or membership now names,
 *    fail with AA_ERR_CONFLICT.
 * 5. Find each entry that is to grant less (intermediates()).
 * 6. In one transaction of pg_global's, write the role changes, and each
 *    entry that is to grant less as granting only what it grants before
 *    and after; read the roles back, and commit.
 * 7. Keep those entries as they were, for aa_abort() to put back if the
 *    database's commit fails, and publish them as written, so no session
 *    sees the database's commit and still holds what it took away.
 * 8. If the roles changed, replace the roles' snapshot with those read.
 */
static int commit_changes(aa_session_t *s) {
  bool roles = nullptr != s->working;
  sm_session_t *session;

  std::vector<aa_oid_t> drops = drops_of(s);

  // Changes to objects' entries commit one transaction at a time, to the
  // end of aa_post_commit() or aa_abort(): read the entries under it, as
  // the commit before left them. A role's drop too, so no entry that
  // names the role commits while it is checked.
  if ((!s->changes.empty() || !s->dropped_dbs.empty() || !drops.empty()) &&
      !s->objects_committing && 0 != take_objects_order(s))
    return -1;
  // Under the commit order no commit publishes: an entry changed since it
  // was read would be overwritten, with what another's commit left lost.
  if (s->objects_committing && objects_changed_since_read(s))
    return aa_seterr(AA_ERR_CONFLICT,
                     "Another session changed an owner or ACL since this "
                     "one read it.");
  // One role commit at a time, from before its transaction begins: its
  // snapshot then holds every role commit before it, and the roles it
  // reads back are pg_global's as they are at its commit.
  std::unique_lock<std::mutex> order(s->env->roles_commit_mutex,
                                     std::defer_lock);
  if (roles)
    order.lock();
  // A DROP ROLE and a name of the role cannot both commit.
  if (names_dropped_role(s))
    return aa_seterr(AA_ERR_CONFLICT,
                     "Another session dropped a role that this one names.");
  if (!drops.empty() && drops_named_role(s, drops))
    return aa_seterr(AA_ERR_CONFLICT,
                     "Another session made something depend on a role that "
                     "this one drops.");
  std::vector<intermediate_t> before = intermediates(s);
  if (!roles && before.empty())
    return 0;
  if (0 != write_session(s, &session))
    return -1;
  if (0 != sm_begin(session, SM_XCT_READ_COMMITTED, 0))
    return aa_sm_failed("begin a transaction");

  /*
   * Each object that is to grant less grants, until the database
   * commits, only what it grants before and after: a crash between
   * leaves less granted, not more.
   */
  if (0 != write_roles_and(s, session, before)) {
    (void)sm_abort(session);
    return -1;
  }
  /*
   * The roles as this commit leaves them, read before it, so no read
   * that can fail comes after the commit point.
   */
  auto next = std::make_shared<aa_roles_t>();
  if (roles && 0 != aa_store_read_roles_in(session, next.get())) {
    (void)sm_abort(session);
    return -1;
  }
  if (0 != sm_commit(session)) {
    if (SM_ERR_UPDATED == sm_errnum() || sm_retryable())
      aa_seterr(AA_ERR_CONFLICT,
                "Another session changed pg_authid since this one read it.");
    else
      aa_sm_failed("commit");
    (void)sm_abort(session);
    return -1;
  }
  /* Put back if the database's commit fails (aa_abort()). */
  s->to_restore.clear();
  for (const intermediate_t &i : before)
    s->to_restore.push_back({i.key, i.base, i.base_present, i.middle});
  /* What is taken away goes before the database's commit shows. */
  if (!s->to_restore.empty())
    publish_written(s->env, s->to_restore, false);
  if (!roles)
    return 0;
  s->base.reset();
  s->working.reset();
  s->drop_epochs.clear();
  s->role_undo.clear();
  s->version++;
  s->roles_version++;

  // Replace the snapshot with the roles read: the commits are in order,
  // so no later read is lost to an earlier one.
  std::lock_guard<std::mutex> lock(s->env->mutex);
  s->env->roles.store(next, std::memory_order_release);
  s->env->dropped_roles.insert(drops.begin(), drops.end());
  // The session's caches hold its own change already, but not one of
  // another's it has not seen: it is up to date only if it was before.
  bool fresh = s->epoch == s->env->epoch.load();
  uint64_t epoch = ++s->env->epoch;
  if (fresh)
    s->epoch = epoch;
  return 0;
}

/*
 * At the commit of the session's transaction, before the database's:
 * commit_changes(), and keep the objects' commit order only if entries
 * are left for aa_post_commit() or aa_abort(). A failed commit wrote
 * nothing, and a drop of a role alone is done.
 */
int aa_commit(aa_session_t *s) {
  int rc = commit_changes(s);

  if (0 != rc || (s->changes.empty() && s->dropped_dbs.empty()))
    release_objects_order(s);
  return rc;
}

/*
 * At the abort of the session's transaction: forget its changes, and put
 * back the entries aa_commit() wrote before the database's commit, which
 * failed.
 */
int aa_abort(aa_session_t *s) {
  std::vector<aa_restore_t> restore = std::move(s->to_restore);
  // The commit order goes once what is put back is written.
  objects_order_release_t release{s};

  if (nullptr != s->working)
    s->roles_version++;
  s->base.reset();
  s->working.reset();
  s->changes.clear();
  s->version++;
  s->dropped_dbs.clear();
  s->drop_epochs.clear();
  s->role_undo.clear();
  s->to_restore.clear();
  s->settled = false;
  // The temporary objects' owners and ACLs, as the transaction began.
  undo_temp(s, 0);
  if (restore.empty())
    return 0;
  int rc = write_objects(s, [&](sm_tbl_t *tbl) {
    // An entry that was none goes, so its object is again what none means.
    for (const aa_restore_t &r : restore)
      if (0 != aa_store_write_object(tbl, r.key, r.present ? &r.object : NULL))
        return -1;
    return 0;
  });
  if (0 == rc)
    publish_written(s->env, restore, true);
  return rc;
}

/*
 * Replace the objects' snapshot with it as committed, with the changes
 * last and the databases dropped applied, under the lock; record which
 * objects changed, for other sessions' caches. The new snapshot shares
 * with the old one the pages that do not change.
 */
static void publish_objects(aa_env_t *env,
                            const std::map<aa_key_t, const aa_change_t *> &last,
                            const std::vector<aa_dropped_db_t> &dropped) {
  // Held so the snapshot, its epoch and changed move as one.
  std::lock_guard<std::mutex> lock(env->mutex);
  auto next = std::make_shared<aa_objects_t>(
      *env->objects.load(std::memory_order_relaxed));
  uint64_t epoch = env->objects_epoch.load() + 1;
  aa_entry_changes_t changes;

  for (const auto &[key, c] : last) {
    changes[key] = c->present ? &c->object : NULL;
    env->changed.push_back(
        {epoch, key,
         c->present || c->level < 0 ? c->object.classid : AA_CLASS_NONE});
  }
  next->apply(changes);
  for (const aa_dropped_db_t &d : dropped) {
    next->drop_database(d.dbid);
    env->changed.push_back({epoch, aa_key_t(d.dbid, 0), AA_CLASS_DATABASE});
  }
  // Trim to what is kept, noting the newest epoch that lost an entry:
  // one epoch may span the trim, its first entries gone, its last kept.
  while (env->changed.size() > CHANGED_KEPT) {
    env->changed_lost = std::max(env->changed_lost, env->changed.front().epoch);
    env->changed.pop_front();
  }
  env->objects.store(next, std::memory_order_release);
  env->objects_epoch.store(epoch);
}

/*
 * Replace the objects' snapshot with the entries aa_commit() wrote, so
 * what a commit takes away is gone before the database's commit, and the
 * privileges in force are those a restart reads. If undo, replace it with
 * the entries as they were before, which aa_abort() wrote back; an entry
 * that had none goes, its class recorded (level -1), so a host drops what
 * it caches of its class.
 */
static void publish_written(aa_env_t *env,
                            const std::vector<aa_restore_t> &written,
                            bool undo) {
  std::vector<aa_change_t> changes;
  std::map<aa_key_t, const aa_change_t *> last;

  // Reserved so the pointers in last stay valid.
  changes.reserve(written.size());
  for (const aa_restore_t &r : written) {
    changes.push_back({undo ? -1 : 0, r.key, !undo || r.present,
                       undo ? r.object : r.middle, 0});
    last[r.key] = &changes.back();
  }
  publish_objects(env, last, std::vector<aa_dropped_db_t>());
}

/*
 * After the database's commit: write the transaction's changes to
 * objects' entries, in one transaction of pg_global's.
 * 1. Write each object's entry as the transaction left it.
 * 2. Remove the entries of the databases it dropped.
 * 3. If the writes succeed, replace the objects' snapshot
 *    (publish_objects()). If they fail, it keeps the entries aa_commit()
 *    published, which pg_global keeps: less is granted, as after a
 *    restart.
 * 4. Forget the changes, whether the writes succeed or not.
 */
int aa_post_commit(aa_session_t *s) {
  // The commit order goes once the snapshot is replaced.
  objects_order_release_t release{s};
  std::map<aa_key_t, const aa_change_t *> last;
  std::shared_ptr<const aa_objects_t> all;
  int rc;

  s->to_restore.clear();
  s->settled = false;
  // The temporary objects' owners and ACLs stand: the transaction
  // committed.
  s->temp_undo.clear();
  if (s->changes.empty() && s->dropped_dbs.empty())
    return 0;
  last = last_changes(s);
  all = aa_objects(s->env);
  rc = write_objects(s, [&](sm_tbl_t *tbl) {
    for (const auto &[key, c] : last)
      if (0 != aa_store_write_object(tbl, key, c->present ? &c->object : NULL))
        return -1;
    for (const aa_dropped_db_t &d : s->dropped_dbs)
      for (const aa_key_t &key : all->keys_of(d.dbid))
        if (0 != aa_store_write_object(tbl, key, NULL))
          return -1;
    return 0;
  });
  if (0 == rc)
    publish_objects(s->env, last, s->dropped_dbs);
  s->changes.clear();
  s->dropped_dbs.clear();
  s->version++;
  return rc;
}

/*
 * Whether another session has replaced the roles since this one last
 * asked: true once, and then they are taken to be fresh.
 */
bool aa_roles_moved(aa_session_t *s) {
  uint64_t epoch = s->env->epoch.load();

  if (epoch == s->epoch)
    return false;
  s->epoch = epoch;
  return true;
}

/* Whether another session has changed objects' entries; see aa.h. */
bool aa_objects_stale(const aa_session_t *s) {
  return s->env->objects_epoch.load() != s->objects_epoch;
}

/* Say what changed since this session last asked; see aa.h. */
bool aa_objects_moved(aa_session_t *s, uint64_t dbid, aa_moved_t &out) {
  aa_env_t *env = s->env;
  uint64_t epoch;

  out = aa_moved_t();
  if (env->objects_epoch.load() == s->objects_epoch)
    return false;
  {
    // Held so no replacement trims changed as it is read.
    std::lock_guard<std::mutex> lock(env->mutex);

    epoch = env->objects_epoch.load();
    // All, if what is kept may not name every object changed since:
    // nothing kept, or an entry of an epoch past this session's trimmed.
    out.all = env->changed.empty() || env->changed_lost > s->objects_epoch;
    out.namespaces = out.databases = out.all;
    if (!out.all)
      for (const aa_changed_t &c : env->changed) {
        if (c.epoch <= s->objects_epoch)
          continue;
        out.databases |= AA_CLASS_DATABASE == c.classid;
        if (c.key.first != dbid || 0 == c.key.second)
          continue;
        out.namespaces |= AA_CLASS_NAMESPACE == c.classid;
        out.oids.push_back(c.key.second);
      }
  }
  s->objects_epoch = epoch;
  return true;
}
