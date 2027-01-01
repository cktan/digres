/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * sealer.cc -- the seal's job (../../COLSTORE.md §10.4): one worker
 * thread for each catalog, which seals the tables queued to it, a
 * row group at a time, each in a READ COMMITTED transaction of its
 * own. The insert path counts the rows put into a column store
 * table's delta store, and their bytes, and queues the table at a
 * full row group's rows or bytes; a scan that reads that many of
 * them queues it too, for counts a restart lost. The same worker compacts
 * a row group that deletes have made a fifth dead into its next version,
 * eliminates one at its last version or under half live, and cleans up the
 * versions no snapshot sees (../../COLSTORE.md §11.1 to §10.4). No job
 * waits for a table's lock: it is tried again each second, and the other
 * tables' jobs go on (ISSUE.md 1.34).
 */

#include "colstore.h"

#include "sm0_arena.h"
#include "sm0_log.h"
#include "ty.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <span>
#include <thread>
#include <tuple>
#include <unordered_map>

namespace sm3 {

namespace {

/* The kinds of a sealer's job. */
enum job_kind_t : int {
  job_seal = 0,
  job_compact = 1,
  job_orphans = 2 /* find old versions a restart left */
};

/*
 * A job: (table, 0, 0, seal or orphans), or (table, rg_id, ver,
 * compaction).
 */
using job_t = std::tuple<uint64_t, uint64_t, uint32_t, int>;

/* A version of a row group of a table: (table, rg_id, ver). */
using tbl_ver_t = std::tuple<uint64_t, uint64_t, uint32_t>;

/* What a sealer keeps of a table, until the table is dropped. */
struct tbl_counts_t {
  col_delta_t delta; /* delta rows put */
  /* The snapshot of the last seal scan: the rows of a commit_ts at or
     below it, which the scan counts, are not counted when their commit
     reports (dg issue 91). */
  uint64_t cut = 0;
  /* Jobs in a row that found too few rows (dg issue 52). */
  uint32_t fruitless = 0;
};

/* A catalog's sealer: its queue, its counts, and its thread. */
struct sealer_t {
  catalog_t *cat = nullptr;
  std::function<sm1::session_t *()> open;
  std::mutex mu;
  std::condition_variable cv;
  /* Jobs, in order. */
  std::deque<job_t> queue;
  std::set<job_t> queued; /* the jobs in queue */
  /* Jobs whose table was locked, or that had no session: queued again
     after a second. */
  std::set<job_t> waiting;
  /* Old versions to clean up, once no snapshot sees them
     (../../COLSTORE.md §11.4): tried each second. */
  std::set<tbl_ver_t> cleanups;
  std::unordered_map<uint64_t, tbl_counts_t> tables; /* see counts_of() */
  std::function<int()> test_before_seal;             /* empty outside tests */
  bool stop = false;
  bool busy = false;       /* a table is being sealed */
  bool no_session = false; /* the last job's did not open; the worker's */
  std::thread thread;
};

/* Every attached catalog's sealer. */
std::mutex g_mu;
std::unordered_map<const catalog_t *, std::shared_ptr<sealer_t>> g_sealers;

/* The sealer of cat, or nullptr; under g_mu. */
sealer_t *sealer_of(const catalog_t *cat) {
  auto it = g_sealers.find(cat);
  return it == g_sealers.end() ? nullptr : it->second.get();
}

/* Queue a job of table oid on z, once; under z->mu. */
void enqueue_locked(sealer_t *z, uint64_t oid, uint64_t rg_id = 0,
                    uint32_t ver = 0, int kind = job_seal) {
  job_t j{oid, rg_id, ver, kind};
  if (z->queued.insert(j).second) {
    z->queue.push_back(j);
    z->cv.notify_one();
  }
}

/*
 * What z keeps of table oid, made if there is none yet; under z->mu.
 * nullptr if the shared catalog has no such table: a temporary one, or one
 * dropped since. A drop leaves the catalog before sealer_forget() takes
 * z->mu, so none is made after it (ISSUE.md 2.9).
 */
tbl_counts_t *counts_of(sealer_t *z, uint64_t oid) {
  auto it = z->tables.find(oid);
  if (it == z->tables.end()) {
    std::shared_lock<std::shared_mutex> l(z->cat->mu);
    if (!z->cat->tables.count(oid)) {
      return nullptr;
    }
    it = z->tables.try_emplace(oid).first;
  }
  return &it->second;
}

/*
 * Whether the count n is a full row group's rows, its bytes in place,
 * or its bytes in all (../../COLSTORE.md §7,
 * ../../COLANNEX_PLAN.md §6.1).
 */
bool count_full(const catalog_t *cat, const col_delta_t &n) {
  return n.rows >= rg_rows(cat) || n.bytes >= rg_bytes(cat) ||
         n.total >= rg_total_bytes(cat);
}

/*
 * A job of table oid found too few rows, in found: the count would be
 * 0 otherwise, as the job's trigger set it, though the delta store
 * holds found (dg issue 52: a delete of a delta row does not take its
 * row from the count). after_seal is true when the job sealed a row
 * group before: its rows left over are no sign of a hovering table.
 * 1. Add found to the count: the count holds only the rows put after
 *    the job began (dg issue 91), which found does not hold.
 * 2. After a second job in a row with too few rows, the table hovers
 *    just under a full row group, and a commit would start a job each
 *    time: take a fifth of a row group off the count, so the next job
 *    comes after that many rows put.
 * 3. A full count queues the table again.
 */
void count_found(sealer_t *z, uint64_t oid, const col_delta_t &found,
                 bool after_seal) {
  std::lock_guard<std::mutex> h(z->mu);
  tbl_counts_t *t = counts_of(z, oid);
  if (!t) {
    return;
  }
  col_delta_t seed = found;
  if (after_seal) {
    t->fruitless = 0;
  }
  if (!after_seal && ++t->fruitless >= 2) {
    seed.rows -= std::min<uint64_t>(seed.rows, rg_rows(z->cat) / 5);
    seed.bytes -= std::min<uint64_t>(seed.bytes, rg_bytes(z->cat) / 5);
    seed.total -= std::min<uint64_t>(seed.total, rg_total_bytes(z->cat) / 5);
  }
  col_delta_t &n = t->delta;
  n.rows += seed.rows;
  n.bytes += seed.bytes;
  n.total += seed.total;
  if (count_full(z->cat, n)) {
    n = col_delta_t();
    enqueue_locked(z, oid);
  }
}

/*
 * Seal table oid until its delta store has too few rows, each row
 * group in a transaction of its own (tbl_seal); a retryable failure
 * tries the row group again, once. A table dropped since ends the job.
 * Too few rows are the count again (count_found). The rows the count
 * holds, and those whose commit is visible but not counted yet, are in
 * the seal's scan, and count_found would count them twice (dg issue 91).
 * So with the table locked, before the scan, in one hold of z->mu:
 * 1. Take the scan's snapshot (sm1::stmt_snapshot). A commit reports
 *    its count after it is visible, so every count held now is of rows
 *    the scan sees.
 * 2. Clear the count.
 * 3. Set the cut to the snapshot: a commit at or below it that reports
 *    later is in the scan, and is not counted; one above it is not in
 *    the scan, and counts.
 * A seal that fails for good gives back the cut of the last scan that
 * ended, or of the last job: no attempt since gave its rows to the count
 * (dg issue 97). The cut of a failed first attempt is not that cut.
 * Returns true if the table is locked, to try the job again: at_scan did
 * not run then, so the count and the cut are as the last seal left them.
 */
bool seal_table(sealer_t *z, session_t *ss, uint64_t oid) {
  int retries = 1;
  bool any_sealed = false;
  uint64_t was_cut = 0; /* the cut to give back */
  {
    std::lock_guard<std::mutex> h(z->mu);
    const tbl_counts_t *t = counts_of(z, oid);
    was_cut = t ? t->cut : 0;
  }
  for (;;) {
    bool sealed = false, locked = false;
    col_delta_t found;
    uint64_t scan_cut = 0;
    std::function<int()> before;
    {
      std::lock_guard<std::mutex> h(z->mu);
      before = z->test_before_seal;
    }
    auto at_scan = [&] {
      std::lock_guard<std::mutex> h(z->mu);
      uint64_t snapshot = 0;
      if (sm1::stmt_snapshot(ss->sm1, snapshot) != 0) {
        return -1;
      }
      // The job's lock keeps the table, so there is one.
      if (tbl_counts_t *t = counts_of(z, oid)) {
        t->delta = col_delta_t();
        t->cut = std::max(t->cut, snapshot);
        scan_cut = t->cut;
      }
      return 0;
    };
    if ((!before || before() == 0) &&
        tbl_seal(ss, oid, sealed, found, at_scan, &locked) == 0) {
      if (locked) {
        return true;
      }
      if (!sealed) {
        count_found(z, oid, found, any_sealed);
        return false;
      }
      any_sealed = true;
      was_cut = scan_cut;
      continue;
    }
    bool again = sm1::retryable() == 1 && retries-- > 0;
    if (sm1::errnum() != sm1::SM_ERR_NOTFOUND && !again) {
      sm0::log_msg(sm1::loglevel_t::warn,
                   "column store: the seal of table {} failed: {}", oid,
                   sm1::errmsg());
    }
    if (!again) {
      std::lock_guard<std::mutex> h(z->mu);
      if (tbl_counts_t *t = counts_of(z, oid)) {
        t->cut = was_cut;
      }
      return false;
    }
  }
}

/*
 * The live rows of version ver of row group rg_id, whose RG key value
 * is value, into live, its rows into rows, and its version 0's rows
 * into rows0: its rows less those its deletes entry counts.
 */
int live_rows(table_t *t, uint64_t rg_id, uint32_t ver, std::string_view value,
              uint64_t &live, uint64_t &rows, uint64_t &rows0) {
  rg_meta_t meta;
  uint32_t ndead = 0;
  if (rg_meta_decode(value, meta) != 0 ||
      col_count_dead(t, rg_id, ver, ndead) != 0) {
    return -1;
  }
  rows = meta.rows;
  rows0 = meta.rows0 != 0 ? meta.rows0 : meta.rows;
  live = rows - std::min<uint64_t>(ndead, rows);
  return 0;
}

/* What a compaction's job does with a row group's version. */
enum rg_plan_t : int { plan_none = 0, plan_compact = 1, plan_eliminate = 2 };

/*
 * What to do with version ver of row group rg_id of table t, into
 * plan (../../COLSTORE.md §11.2, §11.3):
 * 1. Gone, as a job before took it: nothing.
 * 2. Under half its version 0's rows live: eliminate it, so its rows
 *    are sealed again with others. Version 0 was a full row group, of
 *    rg_rows rows or of rg_bytes bytes (../../COLSTORE.md §7).
 * 3. A fifth dead: compact it, or eliminate it at version 3.
 * 4. Else nothing.
 */
int rg_plan(table_t *t, uint64_t rg_id, uint32_t ver, int &plan) {
  plan = plan_none;
  // 1. The version.
  std::string meta;
  int found = sm1::fileset_get(tbl_session(t)->sm1, tbl_def(t).storeid, rg_id,
                               ver, meta);
  if (found <= 0) {
    return found;
  }
  uint64_t live = 0, rows = 0, rows0 = 0;
  if (live_rows(t, rg_id, ver, meta, live, rows, rows0) != 0) {
    return -1;
  }
  // 2. Small; 3. a fifth dead.
  if (live < rows0 / 2) {
    plan = plan_eliminate;
  } else if ((rows - live) * 5 >= rows) {
    plan = ver < rg_last_version ? plan_compact : plan_eliminate;
  }
  return 0;
}

/*
 * Compact or eliminate version ver of row group rg_id of table oid, as
 * rg_plan says, in
 * a READ COMMITTED transaction of its own. A writer in flight makes it
 * give up: the next deletes committed on the row group queue
 * it again. The version done leaves its deletes entry to the
 * snapshots that see it; they go after, by a cleanup. Returns true if the
 * table is locked, to try the job again.
 */
bool compact_rg(sealer_t *z, session_t *ss, uint64_t oid, uint64_t rg_id,
                uint32_t ver) {
  if (begin(ss, sm1::xctlevel_t::read_committed) != 0) {
    return false;
  }
  table_t *t = nullptr;
  bool done = false;
  int plan = plan_none;
  int rc = tbl_tryopen(ss, oid, sm1::SM_LOCKMODE_IX, t);
  if (rc == 1) {
    abort(ss);
    return true;
  }
  if (rc == 0) {
    rc = rg_plan(t, rg_id, ver, plan);
    if (rc == 0 && plan == plan_compact) {
      rc = tbl_compact_rg(t, rg_id, ver, done);
    } else if (rc == 0 && plan == plan_eliminate) {
      rc = tbl_eliminate_rg(t, rg_id, ver, done);
    }
    tbl_close(t);
  }
  if (rc == 0 && commit(ss) == 0) {
    if (done) {
      std::lock_guard<std::mutex> g(z->mu);
      z->cleanups.insert({oid, rg_id, ver});
    }
    return false;
  }
  // A row group gone since, by a job before, ends the job.
  if (sm1::errnum() != sm1::SM_ERR_NOTFOUND) {
    sm0::log_msg(sm1::loglevel_t::warn,
                 "column store: the compaction of row group {} version {} "
                 "of table {} failed: {}",
                 rg_id, ver, oid, sm1::errmsg());
  }
  abort(ss);
  return false;
}

/*
 * The old versions of a table one transaction cleans up: each commit that
 * erases an entry waits for a sync of the log, which costs more than the
 * erases of them all (ISSUE.md 2.38).
 */
constexpr size_t cleanup_batch = 64;

/*
 * Clean up vers, old versions of one table (§11.4), in one READ COMMITTED
 * transaction. Those done are added to finished, and all of them if the
 * table is gone; the others are to try again, as when the table is locked.
 * Returns false if the transaction failed: none is done.
 */
bool cleanup_rgs(session_t *ss, std::span<const tbl_ver_t> vers,
                 std::set<tbl_ver_t> &finished) {
  if (begin(ss, sm1::xctlevel_t::read_committed) != 0) {
    return false;
  }
  table_t *t = nullptr;
  std::vector<tbl_ver_t> erased;
  int rc = tbl_tryopen(ss, std::get<0>(vers[0]), sm1::SM_LOCKMODE_IX, t);
  if (rc == 1) {
    abort(ss);
    return true;
  }
  if (rc == 0) {
    for (const tbl_ver_t &v : vers) {
      bool done = false;
      rc = tbl_cleanup(t, std::get<1>(v), std::get<2>(v), done);
      if (rc != 0) {
        break;
      }
      if (done) {
        erased.push_back(v);
      }
    }
    tbl_close(t); // t stays set: it was open
  }
  if (rc == 0 && commit(ss) == 0) {
    finished.insert(erased.begin(), erased.end());
    return true;
  }
  // With no table open, the table is gone; else a version of vers is, which
  // one of many does not say.
  const bool gone = sm1::errnum() == sm1::SM_ERR_NOTFOUND &&
                    (nullptr == t || vers.size() == 1);
  abort(ss);
  if (gone) {
    finished.insert(vers.begin(), vers.end());
  }
  return gone;
}

/*
 * One pass over z's cleanups, in a session of its own; not under z->mu.
 * 1. Take the next versions of one table, up to cleanup_batch.
 * 2. Clean them up in one transaction.
 * 3. If it failed, clean up each in its own, so that one version that
 *    fails does not keep the others.
 */
void cleanup_pass(sealer_t *z, const std::set<tbl_ver_t> &todo) {
  sm1::session_t *s = z->open();
  session_t *ss = nullptr;
  std::set<tbl_ver_t> finished;
  if (s && session_open(z->cat, s, ss) == 0) {
    // 1. In the set's order, a table's versions are together.
    const std::vector<tbl_ver_t> all(todo.begin(), todo.end());
    for (size_t i = 0, n; i < all.size(); i += n) {
      n = 1;
      while (n < cleanup_batch && i + n < all.size() &&
             std::get<0>(all[i + n]) == std::get<0>(all[i])) {
        n++;
      }
      // 2. Together.
      const std::span<const tbl_ver_t> vers(&all[i], n);
      if (!cleanup_rgs(ss, vers, finished) && n > 1) {
        // 3. Alone.
        for (const tbl_ver_t &v : vers) {
          cleanup_rgs(ss, std::span<const tbl_ver_t>(&v, 1), finished);
        }
      }
    }
    session_close(ss);
  }
  if (s) {
    sm1::closedb(s);
  }
  std::lock_guard<std::mutex> g(z->mu);
  for (const auto &c : finished) {
    z->cleanups.erase(c);
  }
}

/*
 * Give each old version of table oid, with a deletes entry left, a
 * cleanup hint (../../COLSTORE.md §11.4), in a READ COMMITTED transaction
 * of its own. Returns true if the table is locked, to try it again.
 */
bool find_orphans(sealer_t *z, session_t *ss, uint64_t oid) {
  if (begin(ss, sm1::xctlevel_t::read_committed) != 0) {
    return true;
  }
  table_t *t = nullptr;
  std::set<rg_ver_t> vers;
  int rc = tbl_tryopen(ss, oid, sm1::SM_LOCKMODE_IS, t);
  if (rc == 1) {
    abort(ss);
    return true;
  }
  if (rc == 0) {
    rc = col_orphans(t, vers);
    tbl_close(t);
  }
  if (rc != 0 || commit(ss) != 0) {
    // A table dropped since is passed over.
    abort(ss);
    return false;
  }
  std::lock_guard<std::mutex> g(z->mu);
  for (const auto &[rg_id, ver] : vers) {
    z->cleanups.insert({oid, rg_id, ver});
  }
  return false;
}

/*
 * The first pass, at the sealer's start (../../COLSTORE.md §11.4): a
 * restart lost the cleanups' hints, so each column store table's old
 * versions with a deletes entry left are found again.
 * 1. List the column store tables of the catalog.
 * 2. Find the old versions of each, in one session.
 * 3. A table that is locked, or all with no session, waits as a job.
 */
void restart_pass(sealer_t *z) {
  // 1. The column store tables.
  std::vector<uint64_t> oids;
  {
    std::shared_lock<std::shared_mutex> l(z->cat->mu);
    for (const auto &[oid, def] : z->cat->tables) {
      if (def->column_store) {
        oids.push_back(oid);
      }
    }
  }
  if (oids.empty()) {
    return;
  }
  // 2. Their old versions, in a session of the sealer's own.
  std::set<job_t> later;
  sm1::session_t *s = z->open();
  session_t *ss = nullptr;
  bool opened = s && session_open(z->cat, s, ss) == 0;
  for (uint64_t oid : oids) {
    if (!opened || find_orphans(z, ss, oid)) {
      later.insert({oid, 0, 0, job_orphans});
    }
  }
  if (opened) {
    session_close(ss);
  }
  if (s) {
    sm1::closedb(s);
  }
  // 3. The rest, later.
  std::lock_guard<std::mutex> g(z->mu);
  z->waiting.insert(later.begin(), later.end());
}

/*
 * Do job in a session of its own on the database; not under z->mu.
 * Returns true to try it again: its table is locked, or no session opened.
 */
bool do_job(sealer_t *z, const job_t &job) {
  auto [oid, rg_id, ver, kind] = job;
  bool again = true;
  sm1::session_t *s = z->open();
  session_t *ss = nullptr;
  const bool opened = s && session_open(z->cat, s, ss) == 0;
  // Said once, not each second.
  if (!opened && !z->no_session) {
    sm0::log_msg(sm1::loglevel_t::warn,
                 "column store: no session for a job of table {}, which is "
                 "tried again: {}",
                 oid, sm1::errmsg());
  }
  z->no_session = !opened;
  if (opened) {
    again = job_seal == kind      ? seal_table(z, ss, oid)
            : job_compact == kind ? compact_rg(z, ss, oid, rg_id, ver)
                                  : find_orphans(z, ss, oid);
    session_close(ss);
  }
  if (s) {
    sm1::closedb(s);
  }
  return again;
}

/*
 * The worker. Until it is stopped:
 * 1. Wait for a job, or, with a job that waits or a cleanup, for the time
 *    to try those again.
 * 2. At that time, queue the jobs that wait, and make one pass over the
 *    cleanups. The next time is a second after. So a queue that is never
 *    empty does not hold them back, nor they the queue (ISSUE.md 1.44).
 * 3. Else take a job from the queue, and do it.
 */
void work(sealer_t *z) {
  // ty on this thread allocates from an arena of the thread, which the
  // loop resets after each job, so that it does not grow without end.
  sm0::arena_t arena;
  static thread_local sm0::arena_t *t_arena;
  t_arena = &arena;
  // ty keeps its functions per thread, so each thread sets its own.
  ty_set_alloc(
      [](size_t n) -> void * { return t_arena->alloc((n + 7) & ~(size_t)7); },
      [](void *) {});
  // The cleanups a restart lost, found again first.
  restart_pass(z);
  arena.reset();
  // A second from now, by the monotonic clock.
  using steady_t = std::chrono::steady_clock;
  auto in_a_second = [] { return steady_t::now() + std::chrono::seconds(1); };
  auto ready = [z] { return z->stop || !z->queue.empty(); };
  std::unique_lock<std::mutex> g(z->mu);
  steady_t::time_point due = in_a_second();
  for (;;) {
    // 1. Wait.
    if (z->cleanups.empty() && z->waiting.empty()) {
      z->cv.wait(g, ready);
      due = in_a_second();
    } else {
      z->cv.wait_until(g, due, ready);
    }
    if (z->stop) {
      return;
    }
    // 2. The jobs that wait, and the cleanups.
    if (steady_t::now() >= due) {
      for (const auto &[oid, rg_id, ver, kind] : z->waiting) {
        enqueue_locked(z, oid, rg_id, ver, kind);
      }
      z->waiting.clear();
      if (!z->cleanups.empty()) {
        std::set<tbl_ver_t> todo = z->cleanups;
        z->busy = true;
        g.unlock();
        cleanup_pass(z, todo);
        arena.reset();
        g.lock();
        z->busy = false;
        z->cv.notify_all();
      }
      due = in_a_second();
      continue;
    }
    // 3. A job.
    job_t job = z->queue.front();
    z->queue.pop_front();
    z->queued.erase(job);
    z->busy = true;
    g.unlock();
    bool again = do_job(z, job);
    // The job is done: nothing of ty's from it is live.
    arena.reset();
    g.lock();
    if (again) {
      z->waiting.insert(job);
    }
    z->busy = false;
    z->cv.notify_all();
  }
}

} // namespace

/* Start cat's sealer; see colstore.h. */
int sealer_attach(catalog_t *cat, std::function<sm1::session_t *()> open) {
  std::lock_guard<std::mutex> g(g_mu);
  if (sealer_of(cat)) {
    return 0;
  }
  auto z = std::make_shared<sealer_t>();
  z->cat = cat;
  z->open = std::move(open);
  // The worker, which waits for a table to seal.
  z->thread = std::thread(work, z.get());
  g_sealers[cat] = z;
  return 0;
}

/* Stop and join cat's sealer; see colstore.h. */
void sealer_detach(catalog_t *cat) {
  std::shared_ptr<sealer_t> z;
  {
    std::lock_guard<std::mutex> g(g_mu);
    auto it = g_sealers.find(cat);
    if (it == g_sealers.end()) {
      return;
    }
    z = std::move(it->second);
    g_sealers.erase(it);
  }
  {
    std::lock_guard<std::mutex> g(z->mu);
    z->stop = true;
    z->cv.notify_all();
  }
  // The job under way ends its transaction first. A sealer_wait_idle in
  // progress may hold z longer than this call.
  z->thread.join();
}

/* Count rows put into a delta store; see colstore.h. */
void sealer_count(const catalog_t *cat, uint64_t oid, const col_delta_t &d,
                  uint64_t commit_ts) {
  std::lock_guard<std::mutex> g(g_mu);
  sealer_t *z = sealer_of(cat);
  if (!z) {
    return;
  }
  std::lock_guard<std::mutex> h(z->mu);
  // No count of a dropped table. A seal's scan saw the rows at or below its
  // cut, and counted them: dg issue 91.
  tbl_counts_t *t = counts_of(z, oid);
  if (!t || (commit_ts != 0 && commit_ts <= t->cut)) {
    return;
  }
  col_delta_t &n = t->delta;
  n.rows += d.rows;
  n.bytes += d.bytes;
  n.total += d.total;
  if (count_full(cat, n)) {
    n = col_delta_t();
    enqueue_locked(z, oid);
  }
}

/* Forget a dropped table; see colstore.h. */
void sealer_forget(const catalog_t *cat, uint64_t oid) {
  std::lock_guard<std::mutex> g(g_mu);
  sealer_t *z = sealer_of(cat);
  if (z) {
    std::lock_guard<std::mutex> h(z->mu);
    z->tables.erase(oid);
  }
}

/* The tables a sealer keeps counts of; see colstore.h. */
size_t sealer_tables(const catalog_t *cat) {
  std::lock_guard<std::mutex> g(g_mu);
  sealer_t *z = sealer_of(cat);
  if (!z) {
    return 0;
  }
  std::lock_guard<std::mutex> h(z->mu);
  return z->tables.size();
}

/* Queue a row group's version for its compaction; see colstore.h. */
void sealer_enqueue_rg(const catalog_t *cat, uint64_t oid, uint64_t rg_id,
                       uint32_t ver) {
  std::lock_guard<std::mutex> g(g_mu);
  sealer_t *z = sealer_of(cat);
  if (z) {
    std::lock_guard<std::mutex> h(z->mu);
    enqueue_locked(z, oid, rg_id, ver, job_compact);
  }
}

/* Set the seal job's test hook; see colstore.h. */
void sealer_test_before_seal(const catalog_t *cat, std::function<int()> fn) {
  std::lock_guard<std::mutex> g(g_mu);
  sealer_t *z = sealer_of(cat);
  if (z) {
    std::lock_guard<std::mutex> h(z->mu);
    z->test_before_seal = std::move(fn);
  }
}

/* Queue a table for its seal; see colstore.h. */
void sealer_enqueue(const catalog_t *cat, uint64_t oid) {
  std::lock_guard<std::mutex> g(g_mu);
  sealer_t *z = sealer_of(cat);
  if (z) {
    std::lock_guard<std::mutex> h(z->mu);
    enqueue_locked(z, oid);
  }
}

/*
 * Wait until cat's sealer has nothing to do, or is detached; see
 * colstore.h. It shares the sealer, as a detach may run meanwhile.
 */
void sealer_wait_idle(const catalog_t *cat) {
  std::shared_ptr<sealer_t> z;
  {
    std::lock_guard<std::mutex> g(g_mu);
    auto it = g_sealers.find(cat);
    if (it == g_sealers.end()) {
      return;
    }
    z = it->second;
  }
  std::unique_lock<std::mutex> h(z->mu);
  z->cv.wait(h, [&] {
    return z->stop || (z->queue.empty() && z->waiting.empty() && !z->busy);
  });
}

} // namespace sm3
