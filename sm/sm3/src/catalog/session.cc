/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * session.cc -- a session and its overlay (../CATALOG.md §4): the
 * DDL a transaction makes is kept here, tagged with the savepoint
 * depth it was made at, seen by its own lookups first, undone by
 * rollback and abort, and published into the shared catalog when
 * sm1 has committed.
 */

#include "../colstore/colstore.h"
#include "../table/pin.h"
#include "internal.h"
#include "sm0_log.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <unordered_set>

namespace {

/* Drop every change of s made at depth d or deeper. */
void drop_from(sm3::session_t *s, int d) {
  while (!s->tables.empty() && s->tables.back().depth >= d) {
    s->tables.pop_back();
  }
  while (!s->names.empty() && s->names.back().depth >= d) {
    s->names.pop_back();
  }
  while (!s->collations.empty() && s->collations.back().depth >= d) {
    sm2::collation_close(s->collations.back().collation);
    s->collations.pop_back();
  }
  while (!s->nspaces.empty() && s->nspaces.back().depth >= d) {
    s->nspaces.pop_back();
  }
  while (!s->states.empty() && s->states.back().depth >= d) {
    s->states.pop_back();
  }
  while (!s->fkeys.empty() && s->fkeys.back().depth >= d) {
    s->fkeys.pop_back();
  }
  while (!s->sequences.empty() && s->sequences.back().depth >= d) {
    s->sequences.pop_back();
  }
  while (!s->stats.empty() && s->stats.back().depth >= d) {
    s->stats.pop_back();
  }
  while (!s->views.empty() && s->views.back().depth >= d) {
    s->views.pop_back();
  }
  while (!s->col_counts.empty() && s->col_counts.back().depth >= d) {
    s->col_counts.pop_back();
  }
  sm3::col_undo_deletes(s, d);
  // The function sm1 keeps for the prepare goes with what it was added
  // under (dg issue 67).
  if (s->prepare_held && s->prepare_held_depth >= d) {
    s->prepare_held.reset();
  }
}

} // namespace

namespace sm3 {

/*
 * Give the sealer's counts s made at depth d or deeper to depth d - 1,
 * and the number of map entries it updated:
 * 1. Find the shallowest entry at depth d or deeper. The entries are in
 *    depth order.
 * 2. The destination is the entry at d - 1 just before it, if there is
 *    one. With none, the entry itself moves to d - 1, and is it.
 * 3. Add each of the other entries to the destination, once, and drop
 *    them. An entry added to its neighbour, level by level, would add
 *    what the deeper ones gave it again at each level.
 */
size_t merge_counts(std::vector<col_counts_t> &v, int d) {
  size_t first = v.size();
  while (first > 0 && v[first - 1].depth >= d) {
    first--;
  }
  if (first == v.size()) {
    return 0;
  }
  size_t to = first;
  if (first > 0 && v[first - 1].depth == d - 1) {
    to = first - 1;
  } else {
    v[first].depth = d - 1;
  }
  size_t updates = 0;
  for (size_t i = to + 1; i < v.size(); i++) {
    for (const auto &[oid, n] : v[i].inserts) {
      col_delta_t &t = v[to].inserts[oid];
      t.rows += n.rows;
      t.bytes += n.bytes;
      t.total += n.total;
      updates++;
    }
    for (const auto &[key, m] : v[i].marks) {
      col_marks_t &t = v[to].marks[key];
      t = {t.n + m.n, m.before, m.rows};
      updates++;
    }
  }
  v.erase(v.begin() + static_cast<std::ptrdiff_t>(to) + 1, v.end());
  return updates;
}

/* merge_counts on the stack of counts of s. */
size_t merge_counts(session_t *s, int d) {
  return merge_counts(s->col_counts, d);
}

} // namespace sm3

namespace {

/* The counts of a whole transaction's stack v, merged; v is left empty. */
sm3::col_counts_t merged_counts(std::vector<sm3::col_counts_t> &v) {
  sm3::merge_counts(v, 1);
  sm3::col_counts_t out;
  if (!v.empty()) {
    out = std::move(v.back());
    v.clear();
  }
  return out;
}

/* Take the sealer's counts of s's whole transaction, leaving none. */
sm3::col_counts_t take_counts(sm3::session_t *s) {
  return merged_counts(s->col_counts);
}

/*
 * Give the sealer of cat the counts of a transaction that committed at
 * commit_ts, as sm1::committed_ts gives it, and queue the compaction of
 * each row group's version that has a fifth of its rows dead now
 * (../../COLSTORE.md §11.1).
 */
void apply_counts(const sm3::catalog_t *cat, const sm3::col_counts_t &c,
                  uint64_t commit_ts) {
  for (const auto &[oid, d] : c.inserts) {
    sm3::sealer_count(cat, oid, d, commit_ts);
  }
  for (const auto &[key, m] : c.marks) {
    const auto &[oid, rg_id, ver] = key;
    if ((m.before + m.n) * 5 >= m.rows) {
      sm3::sealer_enqueue_rg(cat, oid, rg_id, ver);
    }
  }
}

/* Whether def reads the relation oid. */
bool reads(const sm3::view_def_t &def, uint64_t oid) {
  return std::any_of(def.reads.begin(), def.reads.end(),
                     [&](const auto &r) { return r.relation == oid; });
}

/*
 * s's temporary views other sessions have dropped, and those of its own
 * that read them, directly or through others (VIEW.md §12.4): one may
 * have been made on a doomed view while the drop was under way, and read
 * nothing now. The caller holds the catalog's mutex.
 */
std::unordered_set<uint64_t> doomed_views(const sm3::session_t *s) {
  std::unordered_set<uint64_t> out;
  std::vector<uint64_t> todo = s->doomed;
  while (!todo.empty()) {
    uint64_t v = todo.back();
    todo.pop_back();
    if (!out.insert(v).second) {
      continue;
    }
    for (const auto &[w, def] : s->temp_views) {
      if (reads(*def, v)) {
        todo.push_back(w);
      }
    }
  }
  return out;
}

/* Drop s's doomed temporary views (doomed_views), at its begin. */
void drop_doomed(sm3::session_t *s) {
  std::unique_lock lock(s->cat->mu);
  for (uint64_t v : doomed_views(s)) {
    s->temp_views.erase(v);
    s->cat->temp_readers.erase(v);
    s->temp_seq++;
  }
  s->doomed.clear();
  s->has_doomed.store(false);
}

/*
 * s's doomed temporary views (doomed_views), which it sees no more, as
 * PostgreSQL's session sees no relation another has dropped, though its
 * next begin drops them.
 */
std::unordered_set<uint64_t> hidden_views(const sm3::session_t *s) {
  if (!s->has_doomed.load()) {
    return {};
  }
  std::shared_lock lock(s->cat->mu);
  return doomed_views(s);
}

/* Whether s's transaction has made any DDL. */
bool made_ddl(const sm3::session_t *s) {
  return !s->tables.empty() || !s->names.empty() || !s->collations.empty() ||
         !s->nspaces.empty() || !s->states.empty() || !s->sequences.empty() ||
         !s->stats.empty() || !s->views.empty() || !s->fkeys.empty();
}

/* Whether a name change is of a temporary table's name. */
bool temp_name(const sm3::name_change_t &c) {
  return c.name.first == sm3::nsp_temp;
}

/*
 * Whether s's transaction has made DDL the shared catalog is to
 * learn of: any but a temporary table's. A temporary view's change
 * is in the register of temporary readers (VIEW.md §12.3).
 */
bool made_shared_ddl(const sm3::session_t *s) {
  auto shared = [](const auto &c) { return !c.temp; };
  return std::any_of(s->tables.begin(), s->tables.end(), shared) ||
         !std::all_of(s->names.begin(), s->names.end(), temp_name) ||
         std::any_of(s->states.begin(), s->states.end(), shared) ||
         !s->collations.empty() || !s->nspaces.empty() ||
         !s->sequences.empty() || !s->stats.empty() || !s->views.empty() ||
         !s->fkeys.empty();
}

/*
 * Move s's changes to temporary tables and views into its temporary
 * catalog, in the order they were made, and take them out of the
 * overlay: the shared catalog never learns of them (TEMPTABLE.md §4),
 * but for the register of temporary readers, which a temporary view's
 * change also goes to. The caller holds the catalog's mutex exclusive
 * when s has one.
 */
void publish_temp(sm3::session_t *s) {
  auto temp = [](const auto &c) { return c.temp; };
  // What it moves changes what s looks up: the epoch moves with it.
  if (std::any_of(s->states.begin(), s->states.end(), temp) ||
      std::any_of(s->tables.begin(), s->tables.end(), temp) ||
      std::any_of(s->names.begin(), s->names.end(), temp_name) ||
      std::any_of(s->views.begin(), s->views.end(), temp)) {
    s->temp_seq++;
  }
  for (const sm3::state_change_t &c : s->states) {
    if (!c.temp) {
      continue;
    }
    if (c.status) {
      s->temp_states[c.index] = *c.status;
    } else {
      s->temp_states.erase(c.index);
    }
  }
  std::erase_if(s->states, [](const auto &c) { return c.temp; });
  for (sm3::table_change_t &t : s->tables) {
    if (!t.temp) {
      continue;
    }
    if (t.def) {
      s->temp_tables[t.oid] = std::move(t.def);
    } else {
      s->temp_tables.erase(t.oid);
    }
  }
  std::erase_if(s->tables, [](const auto &c) { return c.temp; });
  for (const sm3::name_change_t &n : s->names) {
    if (!temp_name(n)) {
      continue;
    }
    if (n.oid) {
      s->temp_names[n.name.second] = *n.oid;
    } else {
      s->temp_names.erase(n.name.second);
    }
  }
  std::erase_if(s->names, temp_name);
  for (sm3::view_change_t &v : s->views) {
    if (!v.temp) {
      continue;
    }
    if (v.def) {
      s->cat->temp_readers[v.oid] = {s, v.def};
      s->temp_views[v.oid] = std::move(v.def);
    } else {
      s->cat->temp_readers.erase(v.oid);
      s->temp_views.erase(v.oid);
    }
  }
  std::erase_if(s->views, [](const auto &c) { return c.temp; });
}

/*
 * Move every change of s into the shared catalog, then clear them.
 * The caller holds the catalog's mutex exclusive, and may be another
 * session's thread, which commits for s (commit_txn()).
 */
void publish(sm3::session_t *s) {
  sm3::catalog_t *cat = s->cat;
  // One more publish: what it changes is dated from it.
  uint64_t seq = cat->seq.load() + 1;
  for (sm3::collation_change_t &c : s->collations) {
    cat->collations[c.oid] = c.collation;
    cat->collation_nsp[c.oid] = c.nspoid;
  }
  s->collations.clear();
  for (sm3::nspace_change_t &n : s->nspaces) {
    if (n.name) {
      cat->nspace_oids[*n.name] = n.oid;
      cat->nspaces[n.oid] = std::move(*n.name);
      continue;
    }
    auto old = cat->nspaces.find(n.oid);
    if (old != cat->nspaces.end()) {
      cat->nspace_oids.erase(old->second);
      cat->nspaces.erase(old);
    }
  }
  if (!s->nspaces.empty()) {
    cat->nsp_seq.store(seq);
  }
  s->nspaces.clear();
  for (sm3::sequence_change_t &q : s->sequences) {
    if (q.nspoid) {
      cat->sequence_by_oid[q.oid] = q.name;
      cat->sequence_names[std::move(q.name)] = q.oid;
    } else {
      cat->sequence_by_oid.erase(q.oid);
      cat->sequence_names.erase(q.name);
    }
  }
  s->sequences.clear();
  for (sm3::stats_change_t &c : s->stats) {
    if (c.stats) {
      cat->stats[c.oid] = std::move(c.stats);
      cat->stats_seq[c.oid] = seq;
    } else {
      cat->stats.erase(c.oid);
      cat->stats_seq.erase(c.oid);
    }
  }
  s->stats.clear();
  for (sm3::state_change_t &c : s->states) {
    auto old = cat->index_states.find(c.index);
    bool was_valid = old != cat->index_states.end() &&
                     old->second.state == sm3::index_state_t::valid;
    if (!c.status) {
      // The index has gone, and its count with it.
      cat->index_states.erase(c.index);
      cat->valid_seq.erase(c.index);
      continue;
    }
    // An index valid now and not before became valid here.
    if (c.status->state == sm3::index_state_t::valid && !was_valid) {
      cat->valid_seq[c.index] = seq;
    }
    cat->index_states[c.index] = std::move(*c.status);
  }
  s->states.clear();
  for (sm3::table_change_t &t : s->tables) {
    // The definition it replaces frees its indexes' names, and what finds
    // the table by an index, a foreign key or its store.
    auto old = cat->tables.find(t.oid);
    if (old != cat->tables.end()) {
      for (const sm3::index_def_t &x : old->second->indexes) {
        cat->index_names.erase({old->second->nspoid, x.name});
        cat->index_tables.erase(x.oid);
      }
      for (const sm3::fkey_rec_t &fk : old->second->rec.fkeys) {
        cat->fkey_tables.erase(fk.oid);
      }
      cat->store_tables.erase(old->second->storeid);
    }
    if (t.def) {
      for (const sm3::index_def_t &x : t.def->indexes) {
        cat->index_names[{t.def->nspoid, x.name}] = {t.oid, x.oid};
        cat->index_tables[x.oid] = t.oid;
      }
      for (const sm3::fkey_rec_t &fk : t.def->rec.fkeys) {
        cat->fkey_tables[fk.oid] = t.oid;
      }
      cat->store_tables[t.def->storeid] = t.oid;
      cat->tables[t.oid] = std::move(t.def);
      cat->table_seq[t.oid] = seq;
    } else {
      cat->tables.erase(t.oid);
      cat->table_seq.erase(t.oid);
    }
  }
  s->tables.clear();
  // A key marked valid under the table's IX goes into the
  // definition now in the catalog, which may hold another's change
  // made meanwhile. A rebuild that fails leaves the flag unset in
  // memory: a session that sees it late is only careful.
  for (const sm3::fkey_valid_change_t &c : s->fkeys) {
    auto old = cat->tables.find(c.table);
    if (old == cat->tables.end()) {
      continue;
    }
    sm3::table_rec_t rec = old->second->rec;
    for (sm3::fkey_rec_t &fk : rec.fkeys) {
      if (fk.oid == c.fkey) {
        fk.validated = true;
      }
    }
    sm3::collation_lookup_t lookup = [cat](uint64_t o,
                                           const sm2::collation_t *&out) {
      auto it = cat->collations.find(o);
      out = it == cat->collations.end() ? nullptr : it->second;
      return out != nullptr;
    };
    std::shared_ptr<const sm3::table_def_t> def;
    if (sm3::build_table(lookup, c.table, rec, def) == 0) {
      cat->tables[c.table] = std::move(def);
      cat->table_seq[c.table] = seq;
    }
  }
  s->fkeys.clear();
  for (sm3::view_change_t &v : s->views) {
    if (v.other) {
      // Another session's temporary view leaves the register, and
      // its session drops it at its next begin (VIEW.md §12.4). One
      // whose session has closed is out of it already.
      auto r = cat->temp_readers.find(v.oid);
      if (r != cat->temp_readers.end()) {
        r->second.session->doomed.push_back(v.oid);
        r->second.session->has_doomed.store(true);
        cat->temp_readers.erase(r);
      }
      continue;
    }
    // A view renamed or dropped frees the name it had.
    auto old = cat->views.find(v.oid);
    if (old != cat->views.end()) {
      cat->view_names.erase({old->second->nspoid, old->second->name});
    }
    if (v.def) {
      cat->view_names[{v.def->nspoid, v.def->name}] = v.oid;
      cat->views[v.oid] = std::move(v.def);
      cat->view_seq[v.oid] = seq;
    } else {
      cat->views.erase(v.oid);
      cat->view_seq.erase(v.oid);
    }
  }
  s->views.clear();
  cat->seq.store(seq);
  for (sm3::name_change_t &n : s->names) {
    if (n.oid) {
      cat->table_names[n.name] = *n.oid;
    } else {
      cat->table_names.erase(n.name);
    }
  }
  s->names.clear();
}

/*
 * The table oid as s's own changes or temporary catalog have it: its
 * newest change, nullptr with *dropped set if that change dropped it;
 * else its temporary table; else nullptr, for the shared catalog to say.
 */
std::shared_ptr<const sm3::table_def_t>
session_table(const sm3::session_t *s, uint64_t oid, bool *dropped = nullptr) {
  for (auto it = s->tables.rbegin(); it != s->tables.rend(); ++it) {
    if (it->oid == oid) {
      if (dropped) {
        *dropped = !it->def;
      }
      return it->def;
    }
  }
  // Its own temporary table, which the catalog never has.
  auto own = s->temp_tables.find(oid);
  return own != s->temp_tables.end() ? own->second : nullptr;
}

} // namespace

namespace sm3 {

/* Open a session; see sm3.h. */
int session_open(catalog_t *cat, sm1::session_t *s, session_t *&out) {
  if (!cat || !s) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "session_open: no catalog or no sm1 session");
  }
  out = new session_t{};
  out->sm1 = s;
  out->cat = cat;
  out->level = sm1::xctlevel_t::read_committed;
  return 0;
}

/* Close a session, dropping its overlay; nullptr is a no-op. */
void session_close(session_t *s) {
  if (s == nullptr) {
    return;
  }
  // Its pins go first, so no iterator outlives sm1's session.
  pins_close(s);
  drop_from(s, 0);
  // Its temporary views go, and another session's drop no longer
  // finds them in the register (VIEW.md §12.3).
  if (!s->temp_views.empty()) {
    std::unique_lock lock(s->cat->mu);
    for (const auto &[v, def] : s->temp_views) {
      s->cat->temp_readers.erase(v);
    }
  }
  delete s;
}

/* The sm1 session under s. */
sm1::session_t *session_sm1(const session_t *s) { return s->sm1; }

/* The catalog s reads. */
catalog_t *session_cat(const session_t *s) { return s->cat; }

/* Begin a transaction, with an empty overlay. */
int begin(session_t *s, sm1::xctlevel_t level, bool read_only) {
  // Note how far the catalog has got before the snapshot is taken:
  // what was published by then, the snapshot sees whole.
  uint64_t seq = s->cat->seq.load();
  if (sm1::begin(s->sm1, level, read_only) != 0) {
    return -1;
  }
  // An engine-side abort may have ended the old transaction without
  // a call to this level's abort. Its cursors cannot serve this one.
  close_tree_scans(s);
  release_all_pins(s);
  s->cat->begins.fetch_add(1, std::memory_order_relaxed);
  drop_from(s, 0);
  if (s->has_doomed.load()) {
    drop_doomed(s);
  }
  s->drop_nsps.clear();
  s->level = level;
  s->depth = 0;
  s->snap_seq = seq;
  s->stmt_pinned = false;
  s->in_stmt = false;
  s->in_txn = true;
  return 0;
}

/* Begin a statement; see sm3.h. */
int stmt_begin(session_t *s) {
  // The statement sees every write before it.
  if (col_flush_deletes(s) != 0) {
    return -1;
  }
  // As begin does, and for the same reason; only a READ COMMITTED
  // statement takes a snapshot of its own.
  uint64_t seq = s->cat->seq.load();
  if (sm1::stmt_begin(s->sm1) != 0) {
    return -1;
  }
  if (s->level == sm1::xctlevel_t::read_committed) {
    s->snap_seq = seq;
    s->stmt_pinned = true;
  }
  s->in_stmt = true;
  return 0;
}

/* Begin a statement inside another; see sm3.h. */
int stmt_begin(session_t *s, stmt_t &outer) {
  // It sees the outer one's writes so far.
  if (col_flush_deletes(s) != 0) {
    return -1;
  }
  outer.in_stmt = s->in_stmt;
  outer.snap_seq = s->snap_seq;
  outer.pinned = s->stmt_pinned;
  uint64_t seq = s->cat->seq.load();
  if (sm1::stmt_begin(s->sm1, outer.sm1) != 0) {
    return -1;
  }
  if (s->level == sm1::xctlevel_t::read_committed) {
    s->snap_seq = seq;
    s->stmt_pinned = true;
  }
  s->in_stmt = true;
  return 0;
}

/* End a statement begun inside another; see sm3.h. */
int stmt_end(session_t *s, const stmt_t &outer) {
  // What the statement deleted is its own write, not the outer one's.
  if (col_flush_deletes(s) != 0) {
    return -1;
  }
  if (sm1::stmt_end(s->sm1, outer.sm1) != 0) {
    return -1;
  }
  // The outer statement's view of the catalog, with its snapshot.
  s->snap_seq = outer.snap_seq;
  s->stmt_pinned = outer.pinned;
  s->in_stmt = outer.in_stmt;
  return 0;
}

/* Advance the running statement's mark; see sm3.h. */
int stmt_advance(session_t *s) {
  // Its later reads see its writes so far.
  if (col_flush_deletes(s) != 0) {
    return -1;
  }
  // The snapshot stays, so snap_seq does: only sm1's mark moves.
  return sm1::stmt_advance(s->sm1);
}

/* Whether session may scan an index; see internal.h. */
bool index_usable(const session_t *session, const table_def_t &def,
                  uint64_t oid) {
  const index_def_t *x = nullptr;
  for (const index_def_t &i : def.indexes) {
    if (i.oid == oid) {
      x = &i;
    }
  }
  if (!x || cat_get_index_state(session, oid).state != index_state_t::valid) {
    return false;
  }
  const catalog_t *cat = session->cat;
  std::shared_lock lock(cat->mu);
  // Not valid in the committed catalog: this transaction made it
  // valid, and reads what it wrote.
  auto c = cat->index_states.find(oid);
  if (c == cat->index_states.end() || c->second.state != index_state_t::valid) {
    return true;
  }
  // READ COMMITTED without statements reads each call at a fresh
  // snapshot, newer than anything the catalog holds.
  if (session->level == sm1::xctlevel_t::read_committed &&
      !session->stmt_pinned) {
    return true;
  }
  // Valid since the catalog was loaded, or since a count this
  // session's snapshot is not older than.
  auto v = cat->valid_seq.find(oid);
  return v == cat->valid_seq.end() || v->second <= session->snap_seq;
}

/* Set a savepoint; changes from now are made at its depth. */
int savepoint(session_t *s) {
  // The writes before the savepoint are under it, so none is undone.
  if (col_flush_deletes(s) != 0) {
    return -1;
  }
  int d = sm1::savepoint(s->sm1);
  if (d > 0) {
    s->depth = d;
  }
  return d;
}

/*
 * Roll back to depth, dropping the DDL made since, as sm1 does, and
 * the sealer's counts.
 */
int rollback(session_t *s, int depth) {
  if (sm1::rollback(s->sm1, depth) != 0) {
    return -1;
  }
  // A pinned row stays; a cursor sm1 closed has no row any more.
  pins_rolled_back(s);
  // The mark at depth survives; everything made under it goes.
  drop_from(s, depth);
  s->depth = depth;
  return 0;
}

/*
 * Forget the savepoint at depth, keeping its DDL and the sealer's
 * counts: those now belong to the depth outside it, so a later mark
 * that reuses the depth cannot roll them back.
 */
int forget(session_t *s, int depth) {
  if (sm1::forget(s->sm1, depth) != 0) {
    return -1;
  }
  for (table_change_t &c : s->tables) {
    c.depth = std::min(c.depth, depth - 1);
  }
  for (name_change_t &c : s->names) {
    c.depth = std::min(c.depth, depth - 1);
  }
  for (collation_change_t &c : s->collations) {
    c.depth = std::min(c.depth, depth - 1);
  }
  for (nspace_change_t &c : s->nspaces) {
    c.depth = std::min(c.depth, depth - 1);
  }
  for (state_change_t &c : s->states) {
    c.depth = std::min(c.depth, depth - 1);
  }
  for (fkey_valid_change_t &c : s->fkeys) {
    c.depth = std::min(c.depth, depth - 1);
  }
  for (sequence_change_t &c : s->sequences) {
    c.depth = std::min(c.depth, depth - 1);
  }
  for (stats_change_t &c : s->stats) {
    c.depth = std::min(c.depth, depth - 1);
  }
  for (view_change_t &c : s->views) {
    c.depth = std::min(c.depth, depth - 1);
  }
  merge_counts(s, depth);
  for (auto &[name, d] : s->deletes) {
    d.depth = std::min(d.depth, depth - 1);
  }
  for (rg_delete_undo_t &u : s->del_undo) {
    u.depth = std::min(u.depth, depth - 1);
  }
  s->prepare_held_depth = std::min(s->prepare_held_depth, depth - 1);
  s->depth = depth - 1;
  return 0;
}

/*
 * Commit in sm1 and publish the overlay; a failed commit drops it.
 * With DDL to publish, sm1 publishes it as the commit becomes visible
 * (../CATALOG.md §5.2):
 * 1. sm1 makes the commit durable. The catalog's readers do not wait.
 * 2. With the shared catalog's mutex, it makes the commit visible and
 *    publishes the overlay, perhaps on another session's thread.
 * 3. It releases the table-oid locks. A transaction that gets one
 *    sees the new definition, never the old.
 */
static int commit_txn(session_t *s) {
  // The transaction is over, and its pins with it. If sm1 refuses, a
  // load open or the transaction doomed, it stays active with this
  // side torn down: the caller can only abort it, and abort works.
  s->in_txn = false;
  close_tree_scans(s);
  release_all_pins(s);
  if (!made_shared_ddl(s)) {
    // Nothing for the shared catalog: what there is, is the session's.
    if (sm1::commit(s->sm1) != 0) {
      drop_from(s, 0);
      return -1;
    }
    publish_temp(s);
    return 0;
  }
  if (sm1::commit(s->sm1, s->cat->mu, [s] {
        publish_temp(s);
        publish(s);
      }) != 0) {
    drop_from(s, 0);
    return -1;
  }
  return 0;
}

/*
 * Sweep the namespaces nsps for sequences whose owner table is gone
 * (../SEQUENCE.md §3.5), in a transaction of its own after the
 * commit that dropped a table. A failure is logged: the commit
 * stands, and the next drop in the namespace, or the next open of
 * the database, sweeps again.
 * 1. Begin a READ COMMITTED transaction, so its snapshot sees every
 *    ownership committed before the drop did.
 * 2. Reap each namespace.
 * 3. Commit, or abort if a reap failed.
 */
static void reap_after_commit(session_t *s, const std::vector<uint64_t> &nsps) {
  if (begin(s, sm1::xctlevel_t::read_committed) != 0) {
    sm0::log_msg(sm1::loglevel_t::warn, "orphan sequence sweep: {}",
                 sm1::errmsg());
    return;
  }
  int rc = 0;
  for (size_t i = 0; rc == 0 && i < nsps.size(); i++) {
    rc = reap_orphan_sequences(s, nsps[i]);
  }
  if (rc == 0) {
    rc = commit(s);
  }
  if (rc != 0) {
    std::string why = sm1::errmsg();
    abort(s);
    sm0::log_msg(sm1::loglevel_t::warn, "orphan sequence sweep: {}", why);
  }
}

/* Commit; after a drop of a table, sweep for orphan sequences. */
int commit(session_t *s) {
  // A commit that cannot write its deletes aborts, as one that fails later:
  // the caller has no transaction after it.
  if (col_flush_deletes(s) != 0) {
    const sm1::errnum_t e = sm1::errnum();
    const std::string msg = sm1::errmsg();
    (void)abort(s);
    return sm1::seterr(e, msg);
  }
  // Taken first: a failed commit, and the sweep's own, clear it.
  std::vector<uint64_t> nsps = std::move(s->drop_nsps);
  s->drop_nsps.clear();
  const col_counts_t counts = take_counts(s);
  std::vector<uint64_t> gone; // the shared tables it drops
  for (const table_change_t &t : s->tables) {
    if (!t.def && !t.temp) {
      gone.push_back(t.oid);
    }
  }
  if (commit_txn(s) != 0) {
    return -1;
  }
  // The commit's own, before anything commits again on this thread: the
  // seal's scan may have seen its rows already (dg issue 91).
  const uint64_t commit_ts = sm1::committed_ts();
  // The stores its DDL dropped go now, outside the catalog's mutex:
  // the table-oid lock kept every reader out until the commit, and
  // one after it finds no table (../../GC.md §6). The commit stands
  // if a drop fails; the store goes at the next open.
  if (sm1::finish_drops(s->sm1) != 0) {
    sm0::log_msg(sm1::loglevel_t::warn, "drop after commit: {}", sm1::errmsg());
  }
  // The rows are committed: they count toward each table's seal.
  apply_counts(s->cat, counts, commit_ts);
  for (uint64_t oid : gone) {
    sealer_forget(s->cat, oid);
  }
  // The drop is durable; a sequence it missed is dropped now.
  if (!nsps.empty()) {
    reap_after_commit(s, nsps);
  }
  return 0;
}

/* Prepare, if s's transaction made no DDL; see sm3.h. */
int prepare(session_t *s, std::string_view gid) {
  if (made_ddl(s)) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "prepare: a transaction that made DDL cannot be "
                       "prepared");
  }
  // The deletes are the prepared transaction's, as any write.
  if (col_flush_deletes(s) != 0) {
    return -1;
  }
  // Its pins go before the prepare, as sm1's went, whether or not
  // it succeeds.
  close_tree_scans(s);
  release_all_pins(s);
  // Its counts wait for its COMMIT PREPARED (../../COLSTORE.md §10.4).
  // They ride on the transaction as a function that sm1 runs, on
  // whichever call commits it: not under its gid, which another
  // transaction can use (dg issues 61 to 63).
  // 1. With counts, and no function yet, hand sm1 one that gives the
  //    sealer what the transaction holds. A failed prepare leaves it
  //    there, so the retry fills it again and adds none (dg issue 67).
  // 2. Move the stack of counts into it, as it is: a failed prepare
  //    gives it back, and the commit does the merge.
  // 3. Prepare in sm1.
  // 4. If it fails, take the stack back.
  if (!s->col_counts.empty() && !s->prepare_held) {
    auto held = std::make_shared<std::vector<col_counts_t>>();
    const catalog_t *cat = s->cat;
    if (sm1::on_commit(s->sm1, [held, cat] {
          apply_counts(cat, merged_counts(*held), sm1::committed_ts());
        }) != 0) {
      return -1;
    }
    s->prepare_held = held;
    s->prepare_held_depth = s->depth;
  }
  if (s->prepare_held) {
    *s->prepare_held = std::move(s->col_counts);
    s->col_counts.clear();
  }
  if (sm1::prepare(s->sm1, gid) != 0) {
    if (s->prepare_held) {
      s->col_counts = std::move(*s->prepare_held);
      s->prepare_held->clear();
    }
    return -1;
  }
  // The prepared transaction owns them now, in its function: a later
  // prepare of the session must not touch them (dg issue 74).
  s->prepare_held.reset();
  // The prepared transaction is the coordinator's now.
  s->in_txn = false;
  return 0;
}

/*
 * Commit the prepared transaction gid; see sm3.h. Its counts go to the
 * sealer in the function it carries, which sm1 runs after the commit.
 */
int commit_prepared(session_t *s, std::string_view gid) {
  return sm1::commit_prepared(s->sm1, gid);
}

/* Abort the prepared transaction gid; its counts go with it. */
int abort_prepared(session_t *s, std::string_view gid) {
  return sm1::abort_prepared(s->sm1, gid);
}

/* Abort, dropping the overlay. */
int abort(session_t *s) {
  s->drop_nsps.clear();
  close_tree_scans(s);
  release_all_pins(s);
  drop_from(s, 0);
  s->in_txn = false;
  return sm1::abort(s->sm1);
}

/* Record a table's new definition, or its drop. */
void overlay_table(session_t *s, uint64_t oid,
                   std::shared_ptr<const table_def_t> def, bool temp) {
  s->tables.push_back({s->depth, oid, std::move(def), temp});
}

/* Record a table name taken, or freed. */
void overlay_name(session_t *s, uint64_t nspoid, std::string_view name,
                  std::optional<uint64_t> oid) {
  s->names.push_back({s->depth, {nspoid, std::string(name)}, oid});
}

/* Record a collation created, which the overlay now owns. */
void overlay_collation(session_t *s, uint64_t oid, uint64_t nspoid,
                       sm2::collation_t *collation) {
  s->collations.push_back({s->depth, oid, nspoid, collation});
}

/* Record a table's new statistics, or their going with the table. */
void overlay_stats(session_t *s, uint64_t oid,
                   std::shared_ptr<const stats_t> stats) {
  s->stats.push_back({s->depth, oid, std::move(stats)});
}

/*
 * Record a sequence created in nspoid, or dropped; either way, with
 * the namespace and name it took or freed.
 */
void overlay_sequence(session_t *s, uint64_t oid,
                      std::optional<uint64_t> nspoid, uint64_t name_nspoid,
                      std::string_view name) {
  s->sequences.push_back(
      {s->depth, oid, nspoid, {name_nspoid, std::string(name)}});
}

/* Record a foreign key marked validated; see internal.h. */
void overlay_fkey_valid(session_t *s, uint64_t table, uint64_t fkey) {
  s->fkeys.push_back({s->depth, table, fkey});
}

/* Record a view's new definition, or its drop. */
void overlay_view(session_t *s, uint64_t oid,
                  std::shared_ptr<const view_def_t> def, bool temp) {
  s->views.push_back({s->depth, oid, std::move(def), temp});
}

/* Record the drop of another session's temporary view; see internal.h. */
void overlay_other_drop(session_t *s, uint64_t oid) {
  s->views.push_back({s->depth, oid, nullptr, false, true});
}

/* Record an index's state set, or its going with its index. */
void overlay_state(session_t *s, uint64_t index,
                   std::optional<index_status_t> status, bool temp) {
  s->states.push_back({s->depth, index, std::move(status), temp});
}

/* An index's committed state; see sm3.h. */
index_status_t cat_get_index_state(const catalog_t *cat, uint64_t index_oid) {
  std::shared_lock lock(cat->mu);
  auto it = cat->index_states.find(index_oid);
  return it == cat->index_states.end() ? index_status_t{} : it->second;
}

namespace {

/*
 * f of index_oid's status as s sees it, its own change first, or of
 * nullptr if none is recorded; a committed one under the catalog's
 * mutex, so f reads it in place.
 */
template <typename F>
auto with_index_status(const session_t *s, uint64_t index_oid, F f) {
  for (auto it = s->states.rbegin(); it != s->states.rend(); ++it) {
    if (it->index == index_oid) {
      return f(it->status ? &*it->status : nullptr);
    }
  }
  // Its own temporary table's index, which the catalog never has.
  auto own = s->temp_states.find(index_oid);
  if (own != s->temp_states.end()) {
    return f(&own->second);
  }
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->index_states.find(index_oid);
  return f(it == s->cat->index_states.end() ? nullptr : &it->second);
}

} // namespace

/* An index's state as s sees it: its own change first; see sm3.h. */
index_status_t cat_get_index_state(const session_t *s, uint64_t index_oid) {
  return with_index_status(s, index_oid, [](const index_status_t *st) {
    return st ? *st : index_status_t{};
  });
}

/* The state alone of an index as s sees it; see internal.h. */
index_state_t cat_index_state(const session_t *s, uint64_t index_oid) {
  return with_index_status(s, index_oid, [](const index_status_t *st) {
    return st ? st->state : index_state_t::pending;
  });
}

/* Record a namespace created, or dropped. */
void overlay_nspace(session_t *s, uint64_t oid,
                    std::optional<std::string_view> name) {
  s->nspaces.push_back(
      {s->depth, oid, name ? std::optional<std::string>(*name) : std::nullopt});
}

/*
 * The namespaces as s sees them, oid to name: the shared ones with
 * its own changes over them, the newest of each winning.
 */
static std::map<uint64_t, std::string> nspaces_of(const session_t *s) {
  std::map<uint64_t, std::string> out;
  {
    const catalog_t *cat = s->cat;
    std::shared_lock lock(cat->mu);
    out.insert(cat->nspaces.begin(), cat->nspaces.end());
  }
  for (const nspace_change_t &c : s->nspaces) {
    if (c.name) {
      out[c.oid] = *c.name;
    } else {
      out.erase(c.oid);
    }
  }
  return out;
}

/* The temporary tables as s sees them; see internal.h. */
std::map<uint64_t, std::shared_ptr<const table_def_t>>
temp_tables_of(const session_t *s) {
  std::map<uint64_t, std::shared_ptr<const table_def_t>> out(
      s->temp_tables.begin(), s->temp_tables.end());
  for (const table_change_t &c : s->tables) {
    if (!c.temp) {
      continue;
    }
    if (c.def) {
      out[c.oid] = c.def;
    } else {
      out.erase(c.oid);
    }
  }
  return out;
}

/* s's newest change of the namespace oid, or nullptr if it made none. */
static const nspace_change_t *own_nspace(const session_t *s, uint64_t oid) {
  auto it =
      std::find_if(s->nspaces.rbegin(), s->nspaces.rend(),
                   [&](const nspace_change_t &c) { return c.oid == oid; });
  return it == s->nspaces.rend() ? nullptr : &*it;
}

/*
 * A namespace by name as s sees it; see sm3.h.
 * 1. Its own of that name, if it has not dropped it since. Only the newest
 *    can be there: it dropped an older one before it took the name again.
 * 2. Else the shared one of that name, if it has not dropped it.
 */
bool cat_get_namespace(const session_t *s, std::string_view name,
                       uint64_t &oid) {
  // 1. Its own.
  auto own = std::find_if(
      s->nspaces.rbegin(), s->nspaces.rend(),
      [&](const nspace_change_t &c) { return c.name && *c.name == name; });
  if (own != s->nspaces.rend() && own_nspace(s, own->oid) == &*own) {
    oid = own->oid;
    return true;
  }
  // 2. The shared one.
  uint64_t shared = 0;
  if (!cat_get_namespace(s->cat, name, shared) || own_nspace(s, shared)) {
    return false;
  }
  oid = shared;
  return true;
}

/* The namespaces' names as s sees them, sorted; see sm3.h. */
std::vector<std::string> cat_list_namespaces(const session_t *s) {
  std::vector<std::string> out;
  for (const auto &[oid, name] : nspaces_of(s)) {
    out.push_back(name);
  }
  std::sort(out.begin(), out.end());
  return out;
}

/* A namespace by oid as s sees it; see sm3.h. */
bool cat_get_namespace_name(const session_t *s, uint64_t oid,
                            std::string &name) {
  if (const nspace_change_t *c = own_nspace(s, oid)) {
    if (c->name) {
      name = *c->name;
    }
    return c->name.has_value();
  }
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->nspaces.find(oid);
  if (it == s->cat->nspaces.end()) {
    return false;
  }
  name = it->second;
  return true;
}

/* Whether a namespace holds anything, as s sees it; see internal.h. */
bool nspace_in_use(const session_t *s, uint64_t oid) {
  // Its own collations, and its own tables as they now stand.
  for (const collation_change_t &c : s->collations) {
    if (c.nspoid == oid) {
      return true;
    }
  }
  std::map<uint64_t, bool> own; /* table oid -> in the namespace */
  for (const table_change_t &c : s->tables) {
    own[c.oid] = c.def && c.def->nspoid == oid;
  }
  for (const auto &[t, in] : own) {
    if (in) {
      return true;
    }
  }
  // Its own sequences as they now stand, the last change to each.
  std::map<uint64_t, bool> own_seq; /* sequence oid -> in the namespace */
  for (const sequence_change_t &c : s->sequences) {
    own_seq[c.oid] = c.nspoid && *c.nspoid == oid;
  }
  for (const auto &[q, in] : own_seq) {
    if (in) {
      return true;
    }
  }
  // Its own views as they now stand, the last change to each.
  std::map<uint64_t, bool> own_view; /* view oid -> in the namespace */
  for (const view_change_t &c : s->views) {
    own_view[c.oid] = c.def && c.def->nspoid == oid;
  }
  for (const auto &[v, in] : own_view) {
    if (in) {
      return true;
    }
  }
  // The shared ones, but for the tables, sequences and views it has
  // changed.
  const catalog_t *cat = s->cat;
  std::shared_lock lock(cat->mu);
  for (const auto &[v, def] : cat->views) {
    if (def->nspoid == oid && !own_view.count(v)) {
      return true;
    }
  }
  for (const auto &[c, nsp] : cat->collation_nsp) {
    if (nsp == oid) {
      return true;
    }
  }
  for (const auto &[q, named] : cat->sequence_by_oid) {
    if (named.first == oid && !own_seq.count(q)) {
      return true;
    }
  }
  for (const auto &[t, def] : cat->tables) {
    if (def->nspoid == oid && !own.count(t)) {
      return true;
    }
  }
  return false;
}

/* A collation as s sees it: its own first, then the shared ones. */
bool session_collation(const session_t *s, uint64_t oid,
                       const sm2::collation_t *&out) {
  for (auto it = s->collations.rbegin(); it != s->collations.rend(); ++it) {
    if (it->oid == oid) {
      out = it->collation;
      return true;
    }
  }
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->collations.find(oid);
  out = it == s->cat->collations.end() ? nullptr : it->second;
  return out != nullptr;
}

/* A table as s sees it: its newest change, else the shared one. */
std::shared_ptr<const table_def_t> cat_get_table(const session_t *s,
                                                 uint64_t oid) {
  bool dropped = false;
  std::shared_ptr<const table_def_t> own = session_table(s, oid, &dropped);
  return own || dropped ? own : cat_get_table(s->cat, oid);
}

/* A foreign key by its oid, as s sees it; see sm3.h. */
int cat_get_fkey(const session_t *s, uint64_t oid, uint64_t &table,
                 fkey_rec_t &out) {
  // A table's newest change hides what the catalog has of it.
  std::unordered_set<uint64_t> seen;
  auto look = [&](uint64_t t, const std::shared_ptr<const table_def_t> &d) {
    if (!seen.insert(t).second || !d) {
      return false;
    }
    for (const fkey_rec_t &fk : d->rec.fkeys) {
      if (fk.oid == oid) {
        table = t;
        out = fk;
        return true;
      }
    }
    return false;
  };
  for (auto it = s->tables.rbegin(); it != s->tables.rend(); ++it) {
    if (look(it->oid, it->def)) {
      return 0;
    }
  }
  for (const auto &[t, d] : s->temp_tables) {
    if (look(t, d)) {
      return 0;
    }
  }
  // The committed table that has it, unless s has changed that one.
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->fkey_tables.find(oid);
  return it != s->cat->fkey_tables.end() &&
                 look(it->second, s->cat->tables.at(it->second))
             ? 0
             : 1;
}

namespace {

/*
 * Lock a table's schema, waiting for it or not, then read its
 * definition: 0, or 1 with nothing taken if it would have waited, or
 * -1.
 */
int lock_and_get_table(session_t *s, uint64_t oid, sm1::lockmode_t mode,
                       bool wait, std::shared_ptr<const table_def_t> &out,
                       bool *fresh) {
  // A temporary table is the session's alone: no one to lock out. It
  // is in the session's own changes or temporary catalog, never the
  // shared one, which this need not read.
  out = session_table(s, oid);
  if (out && out->nspoid == nsp_temp) {
    if (fresh) {
      *fresh = true;
    }
    return 0;
  }
  int rc =
      wait ? lock_table(s->sm1, oid, mode) : lock_table_now(s->sm1, oid, mode);
  if (rc != 0) {
    return rc;
  }
  // Under the lock, the definition cannot change until commit;
  // one dropped while this waited is gone. One read of the shared
  // catalog says both what it has and whether it has any.
  std::shared_ptr<const table_def_t> shared = cat_get_table(s->cat, oid);
  bool dropped = false;
  std::shared_ptr<const table_def_t> own = session_table(s, oid, &dropped);
  out = own || dropped ? own : shared;
  if (fresh) {
    *fresh = !shared;
  }
  return out ? 0
             : sm1::seterr(sm1::SM_ERR_NOTFOUND,
                           "table " + std::to_string(oid) + " does not exist");
}

} // namespace

/* A table's version as s sees it; see sm3.h. */
uint64_t cat_table_version(const session_t *s, uint64_t oid) {
  // This transaction's own change of it, not yet published.
  for (const table_change_t &t : s->tables) {
    if (t.oid == oid) {
      return table_version_own;
    }
  }
  for (const stats_change_t &c : s->stats) {
    if (c.oid == oid) {
      return table_version_own;
    }
  }
  catalog_t *cat = s->cat;
  std::shared_lock lock(cat->mu);
  auto count = [](const std::unordered_map<uint64_t, uint64_t> &m,
                  uint64_t key) {
    auto it = m.find(key);
    return it == m.end() ? uint64_t{0} : it->second;
  };
  uint64_t v = std::max(count(cat->table_seq, oid), count(cat->stats_seq, oid));
  // An index of it made valid since: a plan may now use it.
  auto def = cat->tables.find(oid);
  if (def != cat->tables.end()) {
    for (const index_def_t &x : def->second->indexes) {
      v = std::max(v, count(cat->valid_seq, x.oid));
    }
  }
  return v;
}

/* The namespaces' epoch; see sm3.h. */
uint64_t cat_namespace_epoch(const session_t *s) {
  return s->cat->nsp_seq.load();
}

/* The count of the catalog's publishes; see sm3.h. */
uint64_t cat_publishes(const session_t *s) { return s->cat->seq.load(); }

/* The catalog's epoch as s sees it; see sm3.h. */
uint64_t cat_epoch(const session_t *s) {
  if (made_ddl(s)) {
    return epoch_own;
  }
  return s->cat->seq.load() + s->temp_seq;
}

/* Lock a table's schema, then read its definition; see sm3.h. */
int cat_lock_table(session_t *s, uint64_t oid, sm1::lockmode_t mode,
                   std::shared_ptr<const table_def_t> &out, bool *fresh) {
  return lock_and_get_table(s, oid, mode, true, out, fresh);
}

/* As cat_lock_table, if the lock is free now; see sm3.h. */
int cat_trylock_table(session_t *s, uint64_t oid, sm1::lockmode_t mode,
                      std::shared_ptr<const table_def_t> &out, bool *fresh) {
  return lock_and_get_table(s, oid, mode, false, out, fresh);
}

/* The table names in nspoid as s sees them: its changes over the shared. */
std::vector<std::string> cat_list_tables(const session_t *s, uint64_t nspoid) {
  std::map<std::string, bool> seen; /* name -> taken */
  for (const name_change_t &c : s->names) {
    if (c.name.first == nspoid) {
      seen[c.name.second] = c.oid.has_value();
    }
  }
  if (nspoid == nsp_temp) {
    // Its own temporary tables: the catalog has none.
    for (const auto &[name, oid] : s->temp_names) {
      seen.emplace(name, true);
    }
  } else {
    std::shared_lock lock(s->cat->mu);
    for (const auto &[name, oid] : s->cat->table_names) {
      if (name.first == nspoid) {
        seen.emplace(name.second, true);
      }
    }
  }
  std::vector<std::string> out;
  for (const auto &[name, taken] : seen) {
    if (taken) {
      out.push_back(name);
    }
  }
  return out;
}

/* An index by name as s sees it: its tables, overlay first. */
bool cat_get_index(const session_t *s, uint64_t nspoid, std::string_view name,
                   uint64_t &table, uint64_t &index) {
  // An index of def named name, into table and index.
  auto in = [&](uint64_t oid, const table_def_t *def) {
    if (!def || def->nspoid != nspoid) {
      return false;
    }
    for (const index_def_t &x : def->indexes) {
      if (x.name == name) {
        table = oid;
        index = x.oid;
        return true;
      }
    }
    return false;
  };
  // The tables the session changed, each as its newest change has it:
  // that definition is the table's to s, whatever is committed.
  std::vector<uint64_t> changed;
  for (auto it = s->tables.rbegin(); it != s->tables.rend(); ++it) {
    if (std::find(changed.begin(), changed.end(), it->oid) != changed.end()) {
      continue;
    }
    changed.push_back(it->oid);
    if (in(it->oid, it->def.get())) {
      return true;
    }
  }
  auto other = [&](uint64_t oid) {
    return std::find(changed.begin(), changed.end(), oid) == changed.end();
  };
  // Its own temporary tables: the catalog has none.
  if (nspoid == nsp_temp) {
    for (const auto &[oid, def] : s->temp_tables) {
      if (other(oid) && in(oid, def.get())) {
        return true;
      }
    }
    return false;
  }
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->index_names.find({nspoid, std::string(name)});
  if (it == s->cat->index_names.end() || !other(it->second.first)) {
    return false;
  }
  table = it->second.first;
  index = it->second.second;
  return true;
}

/*
 * An index's table by the index's oid; see sm3.h.
 * 1. The tables the session changed, each as its newest change has it: one
 *    that has the index is its table, whatever is committed.
 * 2. The session's own temporary tables, which the catalog has not.
 * 3. The committed index, unless its table is one of step 1's: that change
 *    dropped it.
 */
bool cat_get_index_table(const session_t *s, uint64_t index, uint64_t &table) {
  auto in = [&](uint64_t oid, const table_def_t *def) {
    if (!def ||
        std::none_of(def->indexes.begin(), def->indexes.end(),
                     [&](const index_def_t &x) { return x.oid == index; })) {
      return false;
    }
    table = oid;
    return true;
  };
  std::vector<uint64_t> changed;
  auto other = [&](uint64_t oid) {
    return std::find(changed.begin(), changed.end(), oid) == changed.end();
  };
  // 1.
  for (auto it = s->tables.rbegin(); it != s->tables.rend(); ++it) {
    if (other(it->oid)) {
      changed.push_back(it->oid);
      if (in(it->oid, it->def.get())) {
        return true;
      }
    }
  }
  // 2.
  for (const auto &[oid, def] : s->temp_tables) {
    if (other(oid) && in(oid, def.get())) {
      return true;
    }
  }
  // 3.
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->index_tables.find(index);
  if (it == s->cat->index_tables.end() || !other(it->second)) {
    return false;
  }
  table = it->second;
  return true;
}

/* A table by name as s sees it: its newest name change first. */
std::shared_ptr<const table_def_t>
cat_get_table(const session_t *s, uint64_t nspoid, std::string_view name) {
  for (auto it = s->names.rbegin(); it != s->names.rend(); ++it) {
    if (it->name.first == nspoid && it->name.second == name) {
      return it->oid ? cat_get_table(s, *it->oid) : nullptr;
    }
  }
  uint64_t oid;
  if (nspoid == nsp_temp) {
    // Its own temporary tables: the catalog has none.
    auto it = s->temp_names.find(std::string(name));
    if (it == s->temp_names.end()) {
      return nullptr;
    }
    oid = it->second;
  } else {
    std::shared_lock lock(s->cat->mu);
    auto it = s->cat->table_names.find({nspoid, std::string(name)});
    if (it == s->cat->table_names.end()) {
      return nullptr;
    }
    oid = it->second;
  }
  return cat_get_table(s, oid);
}

} // namespace sm3

namespace sm3 {

/*
 * The views as s sees them, by oid: the shared ones and its own
 * temporary ones, with its own changes over them, the newest of each
 * winning.
 */
static std::map<uint64_t, std::shared_ptr<const view_def_t>>
views_of(const session_t *s) {
  std::map<uint64_t, std::shared_ptr<const view_def_t>> out(
      s->temp_views.begin(), s->temp_views.end());
  for (uint64_t v : hidden_views(s)) {
    out.erase(v);
  }
  {
    std::shared_lock lock(s->cat->mu);
    out.insert(s->cat->views.begin(), s->cat->views.end());
  }
  for (const view_change_t &c : s->views) {
    if (c.def) {
      out[c.oid] = c.def;
    } else {
      out.erase(c.oid);
    }
  }
  return out;
}

/* A view by oid as s sees it: its newest change, else the shared one. */
std::shared_ptr<const view_def_t> cat_get_view(const session_t *s,
                                               uint64_t oid) {
  for (auto it = s->views.rbegin(); it != s->views.rend(); ++it) {
    if (it->oid == oid) {
      return it->def;
    }
  }
  // Its own temporary view, which the catalog never has.
  auto own = s->temp_views.find(oid);
  if (own != s->temp_views.end()) {
    return hidden_views(s).count(oid) ? nullptr : own->second;
  }
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->views.find(oid);
  return it == s->cat->views.end() ? nullptr : it->second;
}

/* A view by name as s sees it; see sm3.h. */
bool cat_get_view(const session_t *s, uint64_t nspoid, std::string_view name,
                  uint64_t &oid) {
  // Its own changes first: the newest definition of each view.
  std::map<uint64_t, std::shared_ptr<const view_def_t>> own;
  for (const view_change_t &c : s->views) {
    own[c.oid] = c.def;
  }
  for (const auto &[v, def] : own) {
    if (def && def->nspoid == nspoid && def->name == name) {
      oid = v;
      return true;
    }
  }
  // Its own temporary views: few, and no map of their names.
  if (nspoid == nsp_temp) {
    std::unordered_set<uint64_t> hidden = hidden_views(s);
    for (const auto &[v, def] : s->temp_views) {
      if (def->name == name && !own.count(v) && !hidden.count(v)) {
        oid = v;
        return true;
      }
    }
    return false;
  }
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->view_names.find({nspoid, std::string(name)});
  // A view this transaction renamed or dropped has the name no more.
  if (it == s->cat->view_names.end() || own.count(it->second)) {
    return false;
  }
  oid = it->second;
  return true;
}

/* A view's version as s sees it; see sm3.h. */
uint64_t cat_view_version(const session_t *s, uint64_t oid) {
  // This transaction's own change of it, not yet published.
  for (const view_change_t &c : s->views) {
    if (c.oid == oid) {
      return table_version_own;
    }
  }
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->view_seq.find(oid);
  return it == s->cat->view_seq.end() ? 0 : it->second;
}

/* The views' names in nspoid as s sees them, sorted; see sm3.h. */
std::vector<std::string> cat_list_views(const session_t *s, uint64_t nspoid) {
  std::vector<std::string> out;
  for (const auto &[v, def] : views_of(s)) {
    if (def->nspoid == nspoid) {
      out.push_back(def->name);
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

/* Whether a temporary name is taken; see internal.h. */
bool temp_name_taken(const session_t *s, std::string_view name, uint64_t oid) {
  for (const auto &[t, def] : temp_tables_of(s)) {
    if (t == oid) {
      continue;
    }
    if (def->name == name) {
      return true;
    }
    for (const index_def_t &x : def->indexes) {
      if (x.name == name) {
        return true;
      }
    }
  }
  for (const auto &[v, def] : views_of(s)) {
    if (v != oid && def->nspoid == nsp_temp && def->name == name) {
      return true;
    }
  }
  return false;
}

/* Another session's temporary view; see internal.h. */
std::shared_ptr<const view_def_t> other_view(const session_t *s, uint64_t oid) {
  for (const view_change_t &c : s->views) {
    if (c.other && c.oid == oid) {
      return nullptr;
    }
  }
  std::shared_lock lock(s->cat->mu);
  auto it = s->cat->temp_readers.find(oid);
  return it == s->cat->temp_readers.end() || it->second.session == s
             ? nullptr
             : it->second.def;
}

/* The views that read a relation; see sm3.h. */
std::vector<view_reader_t> cat_view_readers(const session_t *s, uint64_t oid) {
  std::map<uint64_t, view_reader_t> found;
  for (const auto &[v, def] : views_of(s)) {
    if (reads(*def, oid)) {
      found[v] = {v, def, false};
    }
  }
  // Other sessions' temporary views, s's own being in views_of, but
  // those its transaction has dropped.
  std::unordered_set<uint64_t> dropped;
  for (const view_change_t &c : s->views) {
    if (c.other) {
      dropped.insert(c.oid);
    }
  }
  {
    std::shared_lock lock(s->cat->mu);
    for (const auto &[v, r] : s->cat->temp_readers) {
      if (r.session != s && !dropped.count(v) && reads(*r.def, oid)) {
        found[v] = {v, r.def, true};
      }
    }
  }
  // The map is in oid order, so out is too.
  std::vector<view_reader_t> out;
  for (auto &[v, r] : found) {
    out.push_back(std::move(r));
  }
  return out;
}

/* Lock a view, then read its definition; see sm3.h. */
int cat_lock_view(session_t *s, uint64_t oid, sm1::lockmode_t mode,
                  std::shared_ptr<const view_def_t> &out) {
  // A temporary view is the session's alone: no one to lock out.
  out = cat_get_view(s, oid);
  if (out && out->nspoid == nsp_temp) {
    return 0;
  }
  // Held to the end of the transaction, as a table's is: DDL on the
  // view waits out its readers, and they it.
  if (lock_table(s->sm1, oid, mode) != 0) {
    return -1;
  }
  // Under the lock the definition cannot change until commit, and
  // memory has every commit by the time it is granted.
  out = cat_get_view(s, oid);
  return out ? 0
             : sm1::seterr(sm1::SM_ERR_NOTFOUND,
                           "view " + std::to_string(oid) + " does not exist");
}

} // namespace sm3
