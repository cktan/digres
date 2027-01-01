/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * ssi.cc -- serializable snapshot isolation (../XCTMGR.md §7),
 * after Cahill, Röhm and Fekete, "Serializable Isolation for
 * Snapshot Databases" (SIGMOD 2008), with the refinements of
 * Ports and Grittner, "Serializable Snapshot Isolation in
 * PostgreSQL" (VLDB 2012).
 *
 * Only SERIALIZABLE transactions take part, as in PostgreSQL:
 * they leave SIREAD entries on what they read, and their writes
 * and reads turn those into rw-antidependency edges, kept on both
 * ends. A dangerous structure is T1 -> T2 -> T3, T1 and T3 maybe
 * the same; it fails a transaction only if T3 committed first,
 * before T2 and before T1, and, where T1 committed having written
 * nothing, only if T3 committed before T1's snapshot:
 *
 *   at commit, T2 fails if doomed, or if it is the middle of a
 *   dangerous structure;
 *
 *   an edge T1 -> T2 onto a committed T2 dooms T1 if it makes a
 *   dangerous structure, T1 being the one still running.
 *
 * A doomed transaction keeps running and fails with
 * SM_ERR_SERIALIZATION at its commit (../XCTMGR.md §7.4), so reads and writes
 * never fail for SSI. The rules are still conservative: a
 * structure fails a transaction whether or not it closes a
 * cycle. A prepared transaction's node is marked committed at
 * prepare, with no end until its commit. A transaction restored
 * in doubt after a restart has no node at all: a reader stepping
 * past its versions is doomed (../XCTMGR.md §10).
 *
 * A transaction declared read-only at sm1::begin is read-only
 * to the rules from its begin, and its SIREAD entries go once its
 * snapshot is safe: when every writer concurrent with it has
 * ended without an edge out to a transaction committed before
 * its snapshot (../XCTMGR.md §7.5). Past ssi_max_entries the
 * SIREAD entries are made coarser, and committed nodes are merged into
 * summaries (../XCTMGR.md §7.8).
 */

#include "session.h"
#include "sm0_codec.h"

#include <algorithm>
#include <map>

using namespace sm1_internal;

namespace {

/* The SIREAD point key of (storeid, userkey). */
std::string point_key(uint64_t storeid, rocksdb::Slice key) {
  std::string k;
  // Reserve room for the storeid prefix and the key.
  k.reserve(8 + key.size());
  // Prefix the storeid, so equal keys in different stores differ.
  sm0::put_be64(k, storeid);
  // Append the userkey.
  k.append(key.data(), key.size());
  return k;
}

/* Whether range r covers key. */
bool covers(const ssi_range_t &r, rocksdb::Slice key) {
  // Check the lower bound, if the range has one.
  if (r.has_lo) {
    int c = key.compare(r.lo);
    // Below it, or equal to an exclusive bound: not covered.
    if (c < 0 || (c == 0 && !r.lo_incl)) {
      return false;
    }
  }
  // Check the upper bound, if the range has one.
  if (r.has_hi) {
    int c = key.compare(r.hi);
    // Above it, or equal to an exclusive bound: not covered.
    if (c > 0 || (c == 0 && !r.hi_incl)) {
      return false;
    }
  }
  return true;
}

/* Widen hull h to cover range r too. */
void widen(ssi_range_t &h, const ssi_range_t &r) {
  if (!r.has_lo) {
    h.has_lo = false;
  } else if (h.has_lo) {
    int c = r.lo.compare(h.lo);
    if (c < 0) {
      h.lo = r.lo;
      h.lo_incl = r.lo_incl;
    } else if (c == 0) {
      h.lo_incl = h.lo_incl || r.lo_incl;
    }
  }
  if (!r.has_hi) {
    h.has_hi = false;
  } else if (h.has_hi) {
    int c = r.hi.compare(h.hi);
    if (c > 0) {
      h.hi = r.hi;
      h.hi_incl = r.hi_incl;
    } else if (c == 0) {
      h.hi_incl = h.hi_incl || r.hi_incl;
    }
  }
}

/*
 * Merge r into the closed range of n's that begins where r does; false if
 * there is none. The one range covers what the two did, and no key more, so
 * it adds no failure. A transaction that reads a range again then keeps one
 * entry for it.
 */
bool merge_range(ssi_node_t *n, uint64_t storeid, const ssi_range_t &r) {
  ssi_range_t *had = n->closed.find(storeid, r);
  if (!had) {
    return false;
  }
  widen(*had, r);
  return true;
}

/* Whether the closed range of n's that begins where r does covers r. */
bool covered(const ssi_node_t *n, uint64_t storeid, const ssi_range_t &r) {
  const ssi_range_t *had = n->closed.find(storeid, r);
  if (!had) {
    return false;
  }
  if (!had->has_hi || !r.has_hi) {
    return !had->has_hi;
  }
  int c = had->hi.compare(r.hi);
  return c > 0 || (c == 0 && (had->hi_incl || !r.hi_incl));
}

/*
 * Whether reader r and writer w overlap, so an rw-edge between
 * them matters: r is still running, or ended after w's snapshot.
 */
bool concurrent(const ssi_node_t *r, const ssi_node_t *w) {
  // Running, or ended after the writer began.
  return !r->committed || r->end_ts > w->snapshot_ts;
}

/*
 * When n committed, as T3 of a structure. A prepared node's
 * commit is still to come; it counts as having come first, the
 * reading that can only fail more.
 */
uint64_t commit_early(const ssi_node_t *n) {
  return n->end_ts == UINT64_MAX ? 0 : n->end_ts;
}

/*
 * When n commits, as T1 or T2 of a structure. A node still
 * running, or prepared, counts as committing last, which again
 * can only fail more.
 */
uint64_t commit_late(const ssi_node_t *n) {
  return n->committed ? n->end_ts : UINT64_MAX;
}

/*
 * Whether t1 -> t2 -> t3 is dangerous, for some t2 that commits after t3,
 * where t3 committed at e3 and is not t1: t3 committed before t1 too, and,
 * if t1 is read-only, before t1's snapshot.
 */
bool dangerous_at(const ssi_node_t *t1, uint64_t e3) {
  // T1 committed before T3: no anomaly runs through here.
  if (commit_late(t1) < e3) {
    return false;
  }
  // A read-only T1 that did not see T3: T1, T2, T3 is an order.
  return !(t1->read_only && e3 > t1->snapshot_ts);
}

/*
 * Whether t1 -> t2 -> t3 is dangerous, for some t2 that commits
 * after t3 (../XCTMGR.md §7.4): t3 committed first, before t1 too, and, if t1
 * committed having written nothing, before t1's snapshot. Where
 * t1 is t3, the two-edge cycle, t3's commit is enough.
 */
bool dangerous(const ssi_node_t *t1, const ssi_node_t *t3) {
  // T3 has not committed: nothing to fail yet.
  if (!t3->committed) {
    return false;
  }
  // The cycle of two: T1 is T3, and it committed.
  if (t1 == t3) {
    return true;
  }
  return dangerous_at(t1, commit_early(t3));
}

/*
 * The earliest commit, before committed node w's own, of a transaction w has
 * an edge out to, or UINT64_MAX: what makes w a pivot for a reader to come.
 */
uint64_t earliest_out(const ssi_node_t *w) {
  uint64_t ts = w->gone_out_ts;
  for (const ssi_node_t *t3 : w->out_edges) {
    if (t3->committed) {
      ts = std::min(ts, commit_early(t3));
    }
  }
  return ts < commit_late(w) ? ts : UINT64_MAX;
}

/* Add n to v unless it is there; false if it was. */
bool add_once(std::vector<ssi_node_t *> &v, ssi_node_t *n) {
  if (std::find(v.begin(), v.end(), n) != v.end()) {
    return false;
  }
  v.push_back(n);
  return true;
}

/*
 * Record the edge reader -> writer made by `self`, which is one
 * of the two (../XCTMGR.md §7.3), on both ends. If the writer has committed,
 * it is the middle of any structure the edge makes, and self,
 * the reader, still running, is doomed if one is dangerous.
 */
void add_edge(ssi_node_t *reader, ssi_node_t *writer, ssi_node_t *self) {
  // Record the edge on both ends, once.
  if (add_once(reader->out_edges, writer)) {
    writer->in_edges.push_back(reader);
  }
  // A committed writer is a T2 that will not be checked again.
  if (self == reader && writer->committed) {
    // The T3 that committed first is the most dangerous, and self, still
    // running, is none of them.
    uint64_t e3 = earliest_out(writer);
    if (e3 != UINT64_MAX && dangerous_at(reader, e3)) {
      // Doom self: it fails at its commit.
      self->doomed = true;
    }
  }
}

/* Remove n from v. */
void remove_from(std::vector<ssi_node_t *> &v, ssi_node_t *n) {
  v.erase(std::remove(v.begin(), v.end(), n), v.end());
}

/* Remove n from the readers of point key k. */
void drop_point(db_t *db, ssi_node_t *n, const std::string &k) {
  auto it = db->ssi_points.find(k);
  // Skip a point already gone.
  if (it == db->ssi_points.end()) {
    return;
  }
  remove_from(it->second, n);
  // Drop a list left empty.
  if (it->second.empty()) {
    db->ssi_points.erase(it);
  }
}

/* Remove n's SIREAD entries from the indexes, with ssi_mu held. */
void drop_reads(db_t *db, ssi_node_t *n) {
  db->ssi_entries -= n->points.size() + n->ranges.size();
  n->closed.clear();
  // Remove the node from each of its point entries.
  for (const std::string &k : n->points) {
    drop_point(db, n, k);
  }
  // Remove each of its ranges from its store's list.
  for (auto &r : n->ranges) {
    db->ssi_ranges[r.first].erase(r.second);
  }
  n->points.clear();
  n->ranges.clear();
}

/*
 * Whether writer w has an edge out to a transaction committed
 * before ro's snapshot: what makes ro's snapshot unsafe (../XCTMGR.md §7.5).
 * A prepared one counts as committed first.
 */
bool out_to_earlier(const ssi_node_t *w, const ssi_node_t *ro) {
  // One whose node is gone.
  if (w->gone_out_ts <= ro->snapshot_ts) {
    return true;
  }
  for (const ssi_node_t *t3 : w->out_edges) {
    if (t3->committed && commit_early(t3) <= ro->snapshot_ts) {
      return true;
    }
  }
  return false;
}

/*
 * ro's snapshot is safe: drop its SIREAD entries and its edges,
 * none of which can complete a dangerous structure now (../XCTMGR.md §7.5).
 */
void release(db_t *db, ssi_node_t *ro) {
  // Its SIREAD entries constrain no writer any more.
  drop_reads(db, ro);
  // Nor its edges out: it can no longer be a T1.
  for (ssi_node_t *m : ro->out_edges) {
    remove_from(m->in_edges, ro);
  }
  ro->out_edges.clear();
  ro->safe = true;
}

/*
 * Writer w has ended, committed or not: tell each read-only node
 * waiting on it. For each such node:
 * 1. Stop it waiting on w.
 * 2. Skip it if it is unsafe already.
 * 3. Mark it unsafe if w committed with an edge out to a transaction
 *    committed before its snapshot.
 * 4. Else, if it waits on no writer now, release it: it is safe.
 */
void settle(db_t *db, ssi_node_t *w, bool committed) {
  for (ssi_node_t *ro : w->watchers) {
    remove_from(ro->watching, w);
    // Already unsafe: stays tracked.
    if (ro->unsafe) {
      continue;
    }
    // A pivot's T3 committed before the snapshot: unsafe for good.
    if (committed && out_to_earlier(w, ro)) {
      ro->unsafe = true;
      continue;
    }
    // The last writer it waited on: safe.
    if (ro->watching.empty()) {
      release(db, ro);
    }
  }
  w->watchers.clear();
}

/*
 * Start ro's safe-snapshot watch at its begin (../XCTMGR.md §7.5).
 * 1. If a restored transaction is about, mark ro unsafe at once, and
 *    return.
 * 2. If a writer already committed after its snapshot has an edge out
 *    to one before it, mark ro unsafe at once, and return.
 * 3. Else wait on every writer still running.
 * 4. If there is none, release ro: it is safe at once.
 */
void watch_writers(db_t *db, ssi_node_t *ro) {
  // A restored transaction's edges are unknown (../XCTMGR.md §10).
  for (auto &kv : db->ssi_restored) {
    if (kv.second == 0 || kv.second > ro->snapshot_ts) {
      ro->unsafe = true;
      return;
    }
  }
  // A writer that passed its commit check after the snapshot is
  // concurrent, and its edges out are final.
  for (ssi_node_t *m : db->ssi_nodes) {
    if (m != ro && !m->read_only && m->committed &&
        m->end_ts > ro->snapshot_ts && out_to_earlier(m, ro)) {
      ro->unsafe = true;
      return;
    }
  }
  // Wait on every writer still running.
  for (ssi_node_t *m : db->ssi_nodes) {
    if (m != ro && !m->read_only && !m->committed) {
      m->watchers.push_back(ro);
      ro->watching.push_back(m);
    }
  }
  // None: safe at once.
  if (ro->watching.empty()) {
    release(db, ro);
  }
}

/*
 * Map a committed writer's commit_ts, n->end_ts, to its node, with
 * ssi_mu held. A node with no xid wrote nothing, and its end_ts is
 * not its own: it is left out, as is a prepared node with no end yet.
 */
void index_commit_ts(db_t *db, ssi_node_t *n) {
  if (n->xid != 0 && n->end_ts != UINT64_MAX) {
    db->ssi_by_commit_ts[n->end_ts] = n;
  }
}

/*
 * Whether node n can matter to no transaction now or later, where no live
 * snapshot is older than watermark.
 * 1. One that a session still holds can: the session reads it at its end.
 *    The watermark does not tell, as it can be that node's own snapshot.
 * 2. One that ended at or below the watermark overlaps none.
 * 3. One that wrote nothing can only be a T1, whose T3 committed at or
 *    before its snapshot. The T2 between them overlaps that T3, so its
 *    snapshot is older still: below the watermark there is none. Its end,
 *    visible_ts + 1, would wait for the next write (ISSUE.md 1.113).
 */
bool past(const ssi_node_t *n, uint64_t watermark) {
  return n->ended && (n->end_ts <= watermark ||
                      (n->read_only && n->snapshot_ts <= watermark));
}

/* Unlink node from every index and free it, with ssi_mu held. */
void free_node(db_t *db, ssi_node_t *n) {
  // Remove its SIREAD entries.
  drop_reads(db, n);
  // A writer ending uncommitted: its watchers wait on it no more.
  settle(db, n, false);
  // A read-only node: stop waiting on its writers.
  for (ssi_node_t *w : n->watching) {
    remove_from(w->watchers, n);
  }
  // Unmap its xid, if it wrote.
  if (n->xid != 0) {
    auto it = db->ssi_by_xid.find(n->xid);
    // Only if the map still points at this node.
    if (it != db->ssi_by_xid.end() && it->second == n) {
      db->ssi_by_xid.erase(it);
    }
    // And its commit_ts, if it committed.
    auto cit = db->ssi_by_commit_ts.find(n->end_ts);
    if (cit != db->ssi_by_commit_ts.end() && cit->second == n) {
      db->ssi_by_commit_ts.erase(cit);
    }
  }
  // Drop its edges from the nodes at their other ends.
  for (ssi_node_t *m : n->in_edges) {
    remove_from(m->out_edges, n);
  }
  for (ssi_node_t *m : n->out_edges) {
    remove_from(m->in_edges, n);
  }
  // Unregister the node.
  db->ssi_nodes.erase(n);
  // Free it.
  delete n;
}

/*
 * Free node n, committed, which a reader may still have as the T3 of a
 * structure: each node with an edge out to it remembers when it committed.
 */
void retire_node(db_t *db, ssi_node_t *n) {
  for (ssi_node_t *m : n->in_edges) {
    m->gone_out_ts = std::min(m->gone_out_ts, n->end_ts);
  }
  free_node(db, n);
}

/*
 * What an SSI node costs beside its entries, in entries: a committed writer
 * takes some 700 bytes, and an entry some 170 to 270.
 */
constexpr size_t node_cost = 4;

/* The size of the tracker, in entries, for the limit. */
size_t tracker_size(const db_t *db) {
  return db->ssi_entries + node_cost * db->ssi_nodes.size();
}

/* The entries that coarsen() makes one of: those of a store whose keys, or
   lower bounds, begin with the same two bytes, which are a table's or an
   index's id. A reader of two tables then covers nothing between them. */
using group_t = std::pair<uint64_t, uint16_t>;

/* The group of a range. */
group_t group_of(uint64_t storeid, const ssi_range_t &r) {
  return {storeid, r.has_lo ? key_prefix(r.lo) : uint16_t{0}};
}

/* The group of a point key. */
group_t group_of(const std::string &point) {
  return {sm0::get_be64(point.data()),
          key_prefix(std::string_view(point).substr(8))};
}

/* The range that holds a point key alone. */
ssi_range_t range_of(ssi_node_t *n, const std::string &point) {
  std::string key = point.substr(8);
  return {n, false, true, true, key, true, true, key};
}

/*
 * Make one range of each group of n's SIREAD entries (group_t), with ssi_mu
 * held. The range covers all that the entries did, and more: it can only
 * add edges, and so failures. A range that a cursor will narrow stays.
 * 1. Find each group's hull, and count its entries.
 * 2. Take out the entries of each group that has two or more.
 * 3. Put in the hull of each such group.
 * 4. If the transaction still reads, list where its ranges begin again.
 */
void coarsen(db_t *db, ssi_node_t *n) {
  struct hull_t {
    size_t count = 0;
    ssi_range_t range;
  };
  std::map<group_t, hull_t> hulls;
  const auto add = [&hulls](const group_t &g, const ssi_range_t &r) {
    hull_t &h = hulls[g];
    if (h.count++ == 0) {
      h.range = r;
    } else {
      widen(h.range, r);
    }
  };
  // 1. Find the hulls.
  for (const std::string &k : n->points) {
    add(group_of(k), range_of(n, k));
  }
  for (const auto &r : n->ranges) {
    if (!r.second->open) {
      add(group_of(r.first, *r.second), *r.second);
    }
  }
  // 2. Take out what they cover.
  n->closed.clear();
  std::vector<std::string> points;
  for (std::string &k : n->points) {
    if (hulls[group_of(k)].count < 2) {
      points.push_back(std::move(k));
      continue;
    }
    drop_point(db, n, k);
    db->ssi_entries--;
  }
  n->points.swap(points);
  decltype(n->ranges) ranges;
  for (const auto &r : n->ranges) {
    if (r.second->open || hulls[group_of(r.first, *r.second)].count < 2) {
      ranges.push_back(r);
      continue;
    }
    db->ssi_ranges[r.first].erase(r.second);
    db->ssi_entries--;
  }
  // 3. Put in the hulls.
  for (auto &[group, h] : hulls) {
    if (h.count >= 2) {
      std::list<ssi_range_t> &list = db->ssi_ranges[group.first];
      ranges.emplace_back(group.first,
                          list.insert(list.end(), std::move(h.range)));
      db->ssi_entries++;
    }
  }
  n->ranges.swap(ranges);
  // 4. List them, for the reads to come.
  if (!n->committed) {
    for (const auto &r : n->ranges) {
      if (!r.second->open) {
        n->closed.add(r.first, &*r.second);
      }
    }
  }
}

/*
 * Merge the committed nodes that are read-only, or those that are not, into
 * one, with ssi_mu held (../XCTMGR.md §7.8). The one counts as the last of
 * them to end and the newest of their snapshots, which can only add
 * failures. A committed transaction still has three parts to play:
 * 1. T1, by its SIREAD entries: the summary takes them over.
 * 2. T1, by an edge out to a transaction still running: the summary takes
 *    that over too.
 * 3. T2 or T3, for a reader that steps past its version: ssi_merged keeps
 *    its commit_ts and its earliest_out(), and the nodes that have an edge
 *    out to it remember its commit.
 */
void summarize(db_t *db, bool read_only) {
  std::vector<ssi_node_t *> old;
  for (ssi_node_t *n : db->ssi_nodes) {
    // A prepared one has no end yet, and its session is there.
    if (n->ended && n->read_only == read_only) {
      old.push_back(n);
    }
  }
  if (old.size() < 2) {
    return;
  }
  ssi_node_t *sum = new ssi_node_t;
  sum->committed = true;
  sum->ended = true;
  sum->read_only = read_only;
  db->ssi_nodes.insert(sum);
  // Every earliest_out() before any node goes.
  for (ssi_node_t *n : old) {
    uint64_t out = earliest_out(n);
    sum->gone_out_ts = std::min(sum->gone_out_ts, out);
    // A summary wrote nothing itself: its writers are listed already.
    if (n->xid != 0) {
      db->ssi_merged.push_back({n->end_ts, out});
    }
  }
  for (ssi_node_t *n : old) {
    sum->end_ts = std::max(sum->end_ts, n->end_ts);
    sum->snapshot_ts = std::max(sum->snapshot_ts, n->snapshot_ts);
    // 1. Its entries, a range to a group: the summary's groups are merged
    //    below.
    coarsen(db, n);
    for (const std::string &k : n->points) {
      std::list<ssi_range_t> &list = db->ssi_ranges[sm0::get_be64(k.data())];
      sum->ranges.emplace_back(sm0::get_be64(k.data()),
                               list.insert(list.end(), range_of(sum, k)));
      drop_point(db, n, k);
    }
    n->points.clear();
    for (const auto &r : n->ranges) {
      r.second->owner = sum;
      sum->ranges.push_back(r);
    }
    n->ranges.clear();
    // 2. Its edges out to those still running.
    for (ssi_node_t *m : n->out_edges) {
      if (!m->committed && add_once(sum->out_edges, m)) {
        m->in_edges.push_back(sum);
      }
    }
    // 3. Its edges in.
    retire_node(db, n);
  }
  coarsen(db, sum);
  std::sort(db->ssi_merged.begin(), db->ssi_merged.end(),
            [](const ssi_merged_t &a, const ssi_merged_t &b) {
              return a.commit_ts < b.commit_ts;
            });
}

/*
 * Keep the tracker to about ssi_max entries, with ssi_mu held, after an
 * entry or a node went in (../XCTMGR.md §7.8).
 * 1. Return if it is no larger than ssi_trip.
 * 2. Make the entries of the transactions coarser, those with the most
 *    first, until it is half of ssi_max: the small ones stay exact.
 * 3. If that is not enough, merge the committed transactions.
 * 4. Set the next trip. Running transactions that cannot be made smaller
 *    can hold more than ssi_max, and then it is twice what is left, so
 *    that the work here stays in proportion to the entries made.
 */
void limit(db_t *db) {
  if (tracker_size(db) <= db->ssi_trip) {
    return;
  }
  const size_t target = db->ssi_max / 2;
  const auto entries = [](const ssi_node_t *n) {
    return n->points.size() + n->ranges.size();
  };
  std::vector<ssi_node_t *> nodes;
  for (ssi_node_t *n : db->ssi_nodes) {
    if (entries(n) > 1) {
      nodes.push_back(n);
    }
  }
  std::sort(nodes.begin(), nodes.end(),
            [&](const ssi_node_t *a, const ssi_node_t *b) {
              return entries(a) > entries(b);
            });
  for (ssi_node_t *n : nodes) {
    if (tracker_size(db) <= target) {
      break;
    }
    coarsen(db, n);
  }
  if (tracker_size(db) > target) {
    summarize(db, false);
    summarize(db, true);
  }
  db->ssi_trip = std::max(db->ssi_max, 2 * tracker_size(db));
}

} // namespace

namespace sm1_internal {

namespace {

/* Whether r leaves out its lower bound. */
bool lo_excluded(const ssi_range_t &r) { return r.has_lo && !r.lo_incl; }

/* The hash of where r, of storeid, begins; no bound is as "", included. */
size_t start_hash(uint64_t storeid, const ssi_range_t &r) {
  return std::hash<std::string>()(r.lo) ^ (storeid << 1) ^ lo_excluded(r);
}

} // namespace

/* The slot of a range that begins where r does, or a free one; see db.h. */
size_t ssi_starts_t::probe(size_t hash, uint64_t storeid,
                           const ssi_range_t &r) const {
  const size_t mask = m_slots.size() - 1;
  size_t i = hash & mask;
  for (; m_slots[i].range; i = (i + 1) & mask) {
    const slot_t &slot = m_slots[i];
    if (slot.hash == hash && slot.storeid == storeid &&
        slot.range->lo == r.lo && lo_excluded(*slot.range) == lo_excluded(r)) {
      break;
    }
  }
  return i;
}

/* The range that begins where r does, or nullptr; see db.h. */
ssi_range_t *ssi_starts_t::find(uint64_t storeid, const ssi_range_t &r) const {
  if (m_slots.empty()) {
    return nullptr;
  }
  return m_slots[probe(start_hash(storeid, r), storeid, r)].range;
}

/*
 * Put in r; see db.h. If the table is 3/4 full:
 * 1. At its largest, forget all that is in it.
 * 2. Else move what is in it to a table of twice the size.
 */
void ssi_starts_t::add(uint64_t storeid, ssi_range_t *r) {
  if (4 * (m_used + 1) > 3 * m_slots.size()) {
    if (m_slots.size() == max_slots) {
      std::fill(m_slots.begin(), m_slots.end(), slot_t{});
      m_used = 0;
    } else {
      std::vector<slot_t> old(std::max<size_t>(8, 2 * m_slots.size()));
      old.swap(m_slots);
      const size_t mask = m_slots.size() - 1;
      for (const slot_t &slot : old) {
        if (slot.range) {
          // No two begin at one place: any free slot will do.
          size_t i = slot.hash & mask;
          while (m_slots[i].range) {
            i = (i + 1) & mask;
          }
          m_slots[i] = slot;
        }
      }
    }
  }
  const size_t hash = start_hash(storeid, *r);
  m_slots[probe(hash, storeid, *r)] = {hash, storeid, r};
  m_used++;
}

/* Give a SERIALIZABLE transaction its node. */
void ssi_begin(sm1::session_t *s) {
  // Only SERIALIZABLE transactions take part.
  if (s->level != sm1::xctlevel_t::serializable) {
    return;
  }
  // Create the node at the transaction's snapshot.
  ssi_node_t *n = new ssi_node_t;
  n->snapshot_ts = s->snapshot_ts;
  // Declared read-only: the rules treat it so from now on.
  n->read_only = s->read_only;
  // Hold ssi_mu while registering it.
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  // Register the node.
  s->db->ssi_nodes.insert(n);
  // Attach it to the session.
  s->ssi = n;
  limit(s->db);
  // A declared read-only node waits for its snapshot to be safe.
  if (n->read_only) {
    watch_writers(s->db, n);
  }
}

/* Map the transaction's new xid to its node, before any version. */
void ssi_on_xid(sm1::session_t *s) {
  // Non-SERIALIZABLE transactions have no node.
  if (!s->ssi) {
    return;
  }
  // Hold ssi_mu while updating the map.
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  // Remember the xid on the node.
  s->ssi->xid = s->xid;
  // Map the xid to the node.
  s->db->ssi_by_xid[s->xid] = s->ssi;
}

/* Leave a SIREAD entry on (storeid, key), found or not (../XCTMGR.md §7.2). */
void ssi_on_read(sm1::session_t *s, uint64_t storeid, rocksdb::Slice key) {
  // Non-SERIALIZABLE readers leave no entry.
  if (!s->ssi) {
    return;
  }
  // Build the point key.
  std::string k = point_key(storeid, key);
  // Hold ssi_mu while updating the index.
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  // A safe snapshot leaves no entry.
  if (s->ssi->safe) {
    return;
  }
  // Find or create the key's reader list.
  std::vector<ssi_node_t *> &v = s->db->ssi_points[k];
  // Add this reader once only.
  if (std::find(v.begin(), v.end(), s->ssi) == v.end()) {
    // Add the node to the key's readers.
    v.push_back(s->ssi);
    // Remember the key on the node, for freeing.
    s->ssi->points.push_back(std::move(k));
    s->db->ssi_entries++;
    limit(s->db);
  }
}

/*
 * A read stepped past a version of a concurrent writer (../XCTMGR.md
 * §7.3): writer_xid names it, or, for a stamped version, which
 * carries no xid, writer_xid is 0 and commit_ts names it.
 * 1. Doom the reader if the writer is a restored transaction.
 * 2. If the writer has a node, record the edge.
 * 3. Else a summary may have taken its node, and ssi_merged has it by its
 *    commit_ts. Find that, with ssi_mu let go: it can read CF:txn.
 * 4. If ssi_merged has it, record its commit as a T3's, and doom the
 *    reader if the writer is the middle of a dangerous structure.
 */
void ssi_on_skip(sm1::session_t *s, uint64_t writer_xid, uint64_t commit_ts) {
  // Non-SERIALIZABLE readers make no edges.
  if (!s->ssi) {
    return;
  }
  db_t *db = s->db;
  // Hold ssi_mu while reading and changing flags.
  std::unique_lock<std::mutex> guard(db->ssi_mu);
  // A safe snapshot makes no edge.
  if (s->ssi->safe) {
    return;
  }
  // 1. Stepping past a restored transaction's version dooms the reader:
  // it lost its SIREAD entries and flags at the restart, so its edges
  // out are unknowable (../XCTMGR.md §10).
  for (const auto &kv : db->ssi_restored) {
    if (writer_xid != 0 ? kv.first == writer_xid : kv.second == commit_ts) {
      s->ssi->doomed = true;
      return;
    }
  }
  // 2. Find the writer's node, by its xid or by its commit_ts.
  const auto &index = writer_xid != 0 ? db->ssi_by_xid : db->ssi_by_commit_ts;
  auto it = index.find(writer_xid != 0 ? writer_xid : commit_ts);
  if (it != index.end()) {
    // Record the edge reader -> writer, unless it is ourselves.
    if (it->second != s->ssi) {
      add_edge(s->ssi, it->second, s->ssi);
    }
    return;
  }
  // No writer's node was ever merged: it is not a SERIALIZABLE one.
  if (db->ssi_merged.empty()) {
    return;
  }
  // 3. A node merged before step 2 was committed then, and stays listed
  // while this reader's snapshot, older than its commit, lives.
  if (writer_xid != 0) {
    guard.unlock();
    xct_state_t state = xct_status(db, writer_xid, &commit_ts);
    guard.lock();
    if (state == XCT_ERROR) {
      // It may be one: the reader fails, rather than miss an edge.
      s->ssi->doomed = true;
      return;
    }
    if (state != XCT_COMMITTED) {
      return;
    }
  }
  // 4. Look it up.
  auto m = std::lower_bound(
      db->ssi_merged.begin(), db->ssi_merged.end(), commit_ts,
      [](const ssi_merged_t &a, uint64_t ts) { return a.commit_ts < ts; });
  if (m == db->ssi_merged.end() || m->commit_ts != commit_ts) {
    return; // not a SERIALIZABLE writer
  }
  s->ssi->gone_out_ts = std::min(s->ssi->gone_out_ts, commit_ts);
  if (m->gone_out_ts != UINT64_MAX && dangerous_at(s->ssi, m->gone_out_ts)) {
    s->ssi->doomed = true;
  }
}

/* A write of (storeid, key): an edge from every concurrent reader of it. */
void ssi_on_write(sm1::session_t *s, uint64_t storeid, rocksdb::Slice key) {
  // Non-SERIALIZABLE writers take no part.
  if (!s->ssi) {
    return;
  }
  db_t *db = s->db;
  ssi_node_t *me = s->ssi;
  // Hold ssi_mu while reading entries and changing flags.
  std::lock_guard<std::mutex> guard(db->ssi_mu);
  // Gather every reader whose entry covers the key.
  std::vector<ssi_node_t *> readers;
  // Point entries on exactly this key.
  auto pit = db->ssi_points.find(point_key(storeid, key));
  // Found: take its readers.
  if (pit != db->ssi_points.end()) {
    readers = pit->second;
  }
  // Range entries of this store.
  auto rit = db->ssi_ranges.find(storeid);
  // Found: check each range.
  if (rit != db->ssi_ranges.end()) {
    for (const ssi_range_t &r : rit->second) {
      // The range covers the key: take its owner.
      if (covers(r, key)) {
        readers.push_back(r.owner);
      }
    }
  }
  // Add an edge from each concurrent reader but ourselves.
  for (ssi_node_t *r : readers) {
    // Skip ourselves and readers that ended before we began.
    if (r != me && concurrent(r, me)) {
      // Record the edge reader -> us.
      add_edge(r, me, me);
    }
  }
}

/* Register a scan's requested range, before its snapshot (../ROWSTORE.md §5.6).
 */
void ssi_range_open(sm1::scan_t *c, uint64_t storeid, const char *skey,
                    size_t sklen, int skey_inclusive, const char *ekey,
                    size_t eklen, int ekey_inclusive) {
  sm1::session_t *s = c->session;
  // Non-SERIALIZABLE scans leave no range.
  if (!s->ssi) {
    return;
  }
  // Build the range from the scan's bounds.
  ssi_range_t r;
  // The range belongs to this transaction.
  r.owner = s->ssi;
  // The cursor narrows it at its close: it stays apart until then.
  r.open = true;
  // Record the lower bound, if any.
  r.has_lo = skey != nullptr;
  r.lo_incl = skey_inclusive != 0;
  // Copy the lower bound's bytes.
  if (skey) {
    r.lo.assign(skey, sklen);
  }
  // Record the upper bound, if any.
  r.has_hi = ekey != nullptr;
  r.hi_incl = ekey_inclusive != 0;
  // Copy the upper bound's bytes.
  if (ekey) {
    r.hi.assign(ekey, eklen);
  }
  // Hold ssi_mu while registering the range.
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  // A safe snapshot leaves no range.
  if (s->ssi->safe) {
    return;
  }
  // The transaction read all of it before: that entry stays, whatever this
  // scan reads, so it needs none.
  if (covered(s->ssi, storeid, r)) {
    return;
  }
  // Find or create the store's range list.
  std::list<ssi_range_t> &list = s->db->ssi_ranges[storeid];
  // Append the range; the cursor keeps its position.
  c->ssi_range = list.insert(list.end(), std::move(r));
  // Remember where the range lives, for narrowing.
  c->ssi_storeid = storeid;
  // The cursor now owns a range.
  c->has_ssi_range = true;
  // Remember the range on the node, for freeing.
  s->ssi->ranges.emplace_back(storeid, c->ssi_range);
  s->db->ssi_entries++;
  limit(s->db);
}

} // namespace sm1_internal

/* An SIREAD on a range of keys not stored; see sm1.h. */
int sm1::ssi_read_range(sm1::session_t *s, uint64_t storeid, const char *lo,
                        size_t lolen, int lo_inclusive, const char *hi,
                        size_t hilen, int hi_inclusive) {
  if (xct_check_active(s) != 0) {
    return -1;
  }
  // Non-SERIALIZABLE readers leave no range.
  if (!s->ssi) {
    return 0;
  }
  ssi_range_t r;
  r.owner = s->ssi;
  r.has_lo = lo != nullptr;
  r.lo_incl = lo_inclusive != 0;
  if (lo) {
    r.lo.assign(lo, lolen);
  }
  r.has_hi = hi != nullptr;
  r.hi_incl = hi_inclusive != 0;
  if (hi) {
    r.hi.assign(hi, hilen);
  }
  // Hold ssi_mu while registering the range.
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  // A safe snapshot leaves no range.
  if (s->ssi->safe) {
    return 0;
  }
  // One that begins where a range read before does goes into it.
  if (merge_range(s->ssi, storeid, r)) {
    return 0;
  }
  std::list<ssi_range_t> &list = s->db->ssi_ranges[storeid];
  auto it = list.insert(list.end(), std::move(r));
  // Remember the range on the node, for freeing.
  s->ssi->ranges.emplace_back(storeid, it);
  s->ssi->closed.add(storeid, &*it);
  s->db->ssi_entries++;
  limit(s->db);
  return 0;
}

/* A write of a key not stored, for SSI; see sm1.h. */
int sm1::ssi_write_key(sm1::session_t *s, uint64_t storeid,
                       std::string_view key) {
  if (xct_check_active(s) != 0) {
    return -1;
  }
  ssi_on_write(s, storeid, rocksdb::Slice(key.data(), key.size()));
  return 0;
}

namespace sm1_internal {

/*
 * Narrow a closing scan's range to what it actually traversed
 * (../XCTMGR.md §7.2).
 * 1. If the scan reached the end, keep all of the range.
 * 2. Else, if it examined a key, end the range at the last such key.
 * 3. Else drop the range: nothing was read.
 * 4. Merge a range that stays into the one that begins at the same place, if
 *    the transaction read one before, and drop it then. Else list it, for
 *    the reads to come.
 */
void ssi_range_close(sm1::scan_t *c) {
  // A cursor without a range has nothing to narrow.
  if (!c->has_ssi_range) {
    return;
  }
  sm1::session_t *s = c->session;
  // Hold ssi_mu while editing the range.
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  // The snapshot became safe and its ranges went with it.
  if (s->ssi->safe) {
    c->has_ssi_range = false;
    return;
  }
  // The range this cursor registered.
  ssi_range_t &r = *c->ssi_range;
  // The cursor lets go of it: coarsen() may take it from now on.
  r.open = false;
  c->has_ssi_range = false;
  const bool whole = c->state == 1;
  if (!whole && c->examined) {
    // Cap the range at the last key examined, inclusive.
    r.has_hi = true;
    r.hi = c->last_examined;
    r.hi_incl = true;
  }
  if ((whole || c->examined) && !merge_range(s->ssi, c->ssi_storeid, r)) {
    s->ssi->closed.add(c->ssi_storeid, &r);
    return;
  }
  // Drop the range from the node: it is among the last, as a rule.
  auto &owned = s->ssi->ranges;
  for (auto it = owned.end(); it != owned.begin();) {
    --it;
    if (it->second == c->ssi_range) {
      owned.erase(it);
      break;
    }
  }
  // Drop it from the store's index.
  s->db->ssi_ranges[c->ssi_storeid].erase(c->ssi_range);
  s->db->ssi_entries--;
}

/*
 * The commit check (../XCTMGR.md §7.4). Returns 0 or -1.
 * 1. Fail if the node is doomed.
 * 2. Fail if the node is a pivot.
 * 3. Otherwise mark the node committed at end_ts. From then on the
 *    rules treat it as unable to fail.
 */
int ssi_precommit(sm1::session_t *s, uint64_t end_ts) {
  // Non-SERIALIZABLE transactions pass unchecked.
  if (!s->ssi) {
    return 0;
  }
  // Hold ssi_mu while checking and marking the node.
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  ssi_node_t *n = s->ssi;
  // Fail a doomed transaction.
  if (n->doomed) {
    return -1;
  }
  // Fail the middle of a dangerous structure: a T3 it read past
  // has committed, before it, and a T1 that read past it makes
  // the structure dangerous.
  for (ssi_node_t *t1 : n->in_edges) {
    for (ssi_node_t *t3 : n->out_edges) {
      if (dangerous(t1, t3)) {
        return -1;
      }
    }
    // A T3 whose node is gone. If it is T1 too, T1 is the summary that took
    // it, which counts as ending no earlier.
    if (n->gone_out_ts != UINT64_MAX && dangerous_at(t1, n->gone_out_ts)) {
      return -1;
    }
  }
  // Mark the node committed; the rules can no longer fail it.
  n->committed = true;
  // It reads no more: where its ranges begin is of no use now.
  n->closed.clear();
  // Record when it ended.
  n->end_ts = end_ts;
  // A reader of a stamped version finds a writer by it.
  index_commit_ts(s->db, n);
  // Declared, or having written nothing and not prepared: read-only.
  n->read_only = n->read_only || (s->xid == 0 && end_ts != UINT64_MAX);
  // Its edges out are final: settle the read-only nodes waiting on it.
  settle(s->db, n, true);
  return 0;
}

/*
 * Detach the session from its node at transaction end. A
 * committed node stays for ssi_cleanup; an aborted one goes now:
 * its reads constrain nobody.
 * 1. Free the node, if it is aborted, or already past().
 * 2. Look at the other nodes only if the watermark rose since they were
 *    last looked at: else none of them can go, and a long transaction that
 *    holds the watermark down would make each end walk every node it keeps.
 */
void ssi_end(sm1::session_t *s) {
  // No node, nothing to detach.
  if (!s->ssi) {
    return;
  }
  db_t *db = s->db;
  uint64_t watermark = db_watermark(db);
  {
    // Hold ssi_mu while detaching.
    std::lock_guard<std::mutex> guard(db->ssi_mu);
    ssi_node_t *n = s->ssi;
    // Detach the node from the session.
    s->ssi = nullptr;
    if (!n->committed) {
      // An aborted node constrains nobody: free it now.
      free_node(db, n);
    } else {
      // From now on a cleanup, any session's, may free it.
      n->ended = true;
      if (past(n, watermark)) {
        retire_node(db, n);
      }
    }
    if (watermark <= db->ssi_cleaned_ts) {
      return;
    }
  }
  // Free nodes the watermark has passed.
  ssi_cleanup(db);
}

/*
 * A prepared transaction committed at end_ts: its node, marked
 * committed at prepare with no end yet, gets one; a restored
 * transaction's entry records the commit_ts it must outlive.
 */
void ssi_prepared_committed(sm1::session_t *s, uint64_t end_ts) {
  // Hold ssi_mu while updating the node and restored map.
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  // Give a prepared node its end.
  if (s->ssi) {
    s->ssi->end_ts = end_ts;
    index_commit_ts(s->db, s->ssi);
  }
  // Find the transaction among the restored.
  auto it = s->db->ssi_restored.find(s->xid);
  // Record the commit_ts its entry must outlive.
  if (it != s->db->ssi_restored.end()) {
    it->second = end_ts;
  }
}

/*
 * A prepared transaction aborted: free its node, committed at
 * prepare though it is, and forget it as restored. Its versions
 * are dead, so no reader will step past them any more.
 */
void ssi_prepared_aborted(sm1::session_t *s) {
  // Hold ssi_mu while freeing.
  std::lock_guard<std::mutex> guard(s->db->ssi_mu);
  // Free the node, committed at prepare though it is.
  if (s->ssi) {
    free_node(s->db, s->ssi);
    s->ssi = nullptr;
  }
  // Forget it as restored: its versions are dead.
  s->db->ssi_restored.erase(s->xid);
}

/* Record xid as restored in doubt (../DBMGR.md §9.1). */
void ssi_restore(db_t *db, uint64_t xid) {
  // Hold ssi_mu while updating the restored map.
  std::lock_guard<std::mutex> guard(db->ssi_mu);
  // In doubt: no commit_ts yet.
  db->ssi_restored[xid] = 0;
}

/*
 * Free committed nodes that no active transaction needs any more (past()). A
 * node that stays remembers that it had an edge out to one that goes: it is a
 * committed pivot, and a reader may still make it the middle of a
 * dangerous structure (../XCTMGR.md §7.7).
 */
void ssi_cleanup(db_t *db) {
  // Nothing ended at or below the watermark overlaps a live snapshot.
  uint64_t watermark = db_watermark(db);
  // Hold ssi_mu while freeing.
  std::lock_guard<std::mutex> guard(db->ssi_mu);
  db->ssi_cleaned_ts = std::max(db->ssi_cleaned_ts, watermark);
  // Forget restored transactions the watermark has passed.
  for (auto it = db->ssi_restored.begin(); it != db->ssi_restored.end();) {
    // Committed at or below the watermark: drop it.
    if (it->second != 0 && it->second <= watermark) {
      it = db->ssi_restored.erase(it);
    } else {
      ++it;
    }
  }
  // And the merged writers.
  db->ssi_merged.erase(db->ssi_merged.begin(),
                       std::find_if(db->ssi_merged.begin(),
                                    db->ssi_merged.end(),
                                    [&](const ssi_merged_t &m) {
                                      return m.commit_ts > watermark;
                                    }));
  // Collect committed nodes the watermark has passed.
  std::vector<ssi_node_t *> done;
  for (ssi_node_t *n : db->ssi_nodes) {
    if (past(n, watermark)) {
      done.push_back(n);
    }
  }
  // Free them.
  for (ssi_node_t *n : done) {
    retire_node(db, n);
  }
  // A trip set high by transactions now gone comes down (limit()).
  db->ssi_trip =
      std::min(db->ssi_trip, std::max(db->ssi_max, 2 * tracker_size(db)));
}

} // namespace sm1_internal
