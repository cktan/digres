/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_scan.c -- run an aggregate of columns of a column store table on fx
 * (../../../../../fx/FX_DESIGN.md), the columnar executor.
 *
 * The planner offers this path when the query is
 *
 *   SELECT count(*), count(c), sum(c), min(c), max(c), ...
 *   FROM t [WHERE w <op> const]
 *
 * or, with a key,
 *
 *   SELECT k, count(*), sum(c), ... FROM t [WHERE w <op> const] GROUP BY k
 *
 * where k is an int2, int4, int8, bool or date column, c a column of one
 * of those types or float4 or float8 (but sum is of an int2 or int4
 * alone), and the columns may differ. Each qual of the WHERE, joined by
 * AND, is an integer, date or decimal64 column against a constant (a date
 * against a date or a timestamp). A decimal64 column, or an expression of
 * them with + - and * and constants, is also an argument of count, sum,
 * min and max: it is a calc of the plan, a ty program. It writes the plan's
 * text for fx and keeps it in the CustomScan, with the map of the scan's
 * columns to fx's. The executor opens an sm batch scan of the columns the
 * plan reads as fx's source and reads fx to its end. The
 * one row of an ungrouped aggregate is given at once. The rows of groups
 * are put in a tuplestore, which spills to disk past work_mem, and given
 * from it: the fx execution is closed before the first row goes up, so an
 * error cannot leave it open. Groups past fx's memory limit go to
 * temporary files (sm0 row files, which keep temp_file_limit by a hook) as
 * fx's spill.
 *
 * The planner also offers the aggregate over an inner join of two column
 * store tables on equal integer columns (add_join_path): each table is an sm
 * scan, with the table's filter as an fx execution if it has one; fx joins the
 * two, and aggregates the join's rows. The bigger table by the planner's
 * estimate is the probe side. The scan is a custom scan of no one table.
 *
 * add_fx_path gives a path its cost and its rows. PostgreSQL's plans of the
 * aggregate read the same tables, which have no index, so fx's path wins but
 * where it must spill and a sort of the rows gives their order too.
 */
#include "postgres.h"

#include <algorithm>
#include <deque>
#include <exception>
#include <string_view>
#include <unordered_map>
#include <memory>
#include <string>
#include <vector>

#include "access/fx_scan.h"
#include "access/smstore.h"
#include "access/stratnum.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_opfamily_d.h"
#include "catalog/pg_type_d.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#include "executor/executor.h"
#include "fx.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/pathnode.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "common/file_utils.h"
#include "storage/fd.h"
#include "utils/fmgroids.h"
#include "utils/control_block.h"
#include "utils/lsyscache.h"
#include "utils/numeric.h"
#include "utils/selfuncs.h"
#include "utils/date.h"
#include "datatype/timestamp.h"
#include "utils/rel.h"
#include "utils/tuplestore.h"

namespace {

  /*
   * The bytes the text keys of one source may take, values and table. The
   * planner takes a text key of at most 100,000 distinct values by the
   * statistics: of 64 characters, this is room for about twice that. Past
   * it the statistics are wrong, and the scan fails and does not run out of
   * memory. A value costs its bytes and INTERN_OVERHEAD, for its string and
   * its place in the table.
   */
  constexpr uint64_t INTERN_MEMORY = 64ull << 20;
  constexpr uint64_t INTERN_OVERHEAD = 96;

  /* An error raised by the source, held until fx has returned. */
  struct source_error_t {
    bool pg_error = false;
    std::exception_ptr other;
  };

  /*
   * The values of a text key, each once, and its number: fx's key is the
   * number, an i32, and the scan gives the value back from it. A value is
   * kept where it is first seen, and a number is the place in values.
   */
  struct interned_t {
    std::deque<std::string> values;
    std::unordered_map<std::string_view, int32_t> numbers;
    uint64_t *bytes = nullptr; /* the source's count of the bytes of all */

    /*
     * The number of the varlena at p, a new one if it is new. A delta row
     * of many columns can keep even a short key out of line, as sm's TOAST
     * pointer: its value is read first.
     */
    int32_t number_of(const char *p) {
      if (VARATT_IS_EXTERNAL_SM(p)) {
        struct varlena *v = smstore_fetch_toast((struct varlena *)p);
        const int32_t n =
            number_of(std::string_view(VARDATA(v), VARSIZE(v) - VARHDRSZ));
        pfree(v);
        return n;
      }
      if (VARATT_IS_EXTERNAL(p) || VARATT_IS_COMPRESSED(p))
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("a key of a column store table is out of line")));
      return number_of(std::string_view(VARDATA_ANY(p), VARSIZE_ANY_EXHDR(p)));
    }

    /* The number of the value v, a new one if it is new. */
    int32_t number_of(std::string_view v) {
      auto it = numbers.find(v);
      if (it != numbers.end())
        return it->second;
      // A new value: it is counted against the source's room, before it is
      // kept.
      const uint64_t cost = v.size() + INTERN_OVERHEAD;
      if (*bytes + cost > INTERN_MEMORY)
        ereport(ERROR,
                (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                 errmsg("the text keys of a column store scan outgrow "
                        "the memory limit"),
                 errhint("The statistics of the table expect fewer "
                         "distinct keys than the scan found. Run ANALYZE on "
                         "the table.")));
      *bytes += cost;
      values.emplace_back(v);
      const int32_t n = static_cast<int32_t>(values.size() - 1);
      numbers.emplace(std::string_view(values.back()), n);
      return n;
    }
  };

  /* The source: sm's batch scan of the plan's columns. */
  struct sm_source_t {
    source_error_t *error; /* the execution's, which outlives the source */
    std::unique_ptr<sm_vec_scan_t, decltype(&smstore_end_vec_scan)> scan;
    std::vector<ty_chunk_vec_t> vecs; /* a vector for each column */
    /* What keeps each vector's buffers alive. */
    std::vector<std::shared_ptr<const void>> owners;
    std::vector<uint8_t> deleted; /* a byte a row, or none: sm's flags */
    uint64_t *batches; /* the node's count of the batches read */
    /* A decimal64 column of sm holds (value << 5) | scale a row: fx's d64 is
     * the value alone. The values of such a column, shifted. */
    std::vector<uint8_t> d64;
    std::vector<std::vector<int64_t>> shifted;
    /* A text column of sm is a pointer to a varlena a row: fx's key is its
     * number (interned), an i32. */
    std::vector<uint8_t> text;
    std::vector<interned_t> interned;
    std::vector<std::vector<int32_t>> numbers;
    uint64_t intern_bytes = 0; /* the bytes of every interned value */
  };

  /*
   * What the host gives fx's spill (fx/SPILL_PLAN.md): the directory of its
   * files, which are sm0's row files, and hooks that keep temp_file_limit
   * and log_temp_files, as for a temporary file of fd.c, and that look for
   * a cancel. An error of a hook is held, as a source's is.
   */
  struct spill_host_t {
    source_error_t *error; /* the execution's, which outlives the files */
    std::string dir;       /* where the files go */
  };

  /*
   * What one execution of the scan holds: fx's execution, the source's
   * error and the spill's host. A local owns it, so that fx closes, and
   * deletes the spill's files, as an error unwinds: a failed portal never
   * calls ExecutorEnd.
   */
  struct fx_run_t {
    fx_exec_t *exec = nullptr;
    sm_source_t *source = nullptr; /* fx owns it, until fx_close */
    source_error_t error;
    spill_host_t spill{&error, {}};

    /* Close fx, and with it the sm scan, whichever way the run ends. */
    ~fx_run_t() { fx_close(exec); }
  };

} // namespace

struct fx_state_t {
  CustomScanState scan;
  bool done;
  uint64 batches;        /* the batches the source read, for EXPLAIN ANALYZE */
  /* What each execution of fx did, for EXPLAIN ANALYZE: the aggregate, and
   * of a join, the join and the filters of its two tables. */
  fx_stats_t agg, join, probe, build;
  Tuplestorestate *rows; /* the groups' rows, once they are made */
  TupleTableSlot *out;   /* a slot that can hold the tuplestore's rows */
};

/*
 * The source's next: read one batch from sm. A PostgreSQL error, or any
 * other exception, must not unwind through fx: it is held, and fx is told
 * the source failed.
 */
static int fx_sm_next(void *ctx, uint32_t max_n, fx_batch_t &batch) {
  auto *src = static_cast<sm_source_t *>(ctx);
  try {
    pg_try_scope_t scope;
    const std::vector<ty_chunk_vec_t> &vecs = src->vecs;
    do {
      CHECK_FOR_INTERRUPTS();
      // The batch before is released as the next is read.
      for (auto &owner : src->owners)
        owner.reset();
      if (!smstore_next_vec_batch(src->scan.get(), max_n, src->vecs.data(),
                                  src->owners.data(), src->deleted))
        return 1;
    } while (0 == vecs[0].n);
    ++*src->batches;
    batch.n = vecs[0].n;
    for (size_t i = 0; i < vecs.size(); ++i) {
      batch.cols[i] = vecs[i];
      if (src->text[i]) {
        // The numbers of a flat column's values, or of a dictionary's
        // entries, which the codes then name. A null row has no value, and a
        // deleted row of a flat column is not read: fx never sees it, and its
        // value is not kept, or fetched from out of line.
        const size_t count = vecs[i].dict_n ? vecs[i].dict_n : vecs[i].n;
        const auto *in = static_cast<const char *const *>(vecs[i].values);
        std::vector<int32_t> &ids = src->numbers[i];
        ids.assign(count, 0);
        const bool has_deleted = !vecs[i].dict_n && !src->deleted.empty();
        for (size_t r = 0; r < count; ++r) {
          if (!vecs[i].dict_n && vecs[i].flags &&
              (vecs[i].flags[r] & TY_VEC_NULL))
            continue;
          if (has_deleted && src->deleted[r])
            continue;
          ids[r] = src->interned[i].number_of(in[r]);
        }
        batch.cols[i].values = ids.data();
        continue;
      }
      if (!src->d64[i])
        continue;
      // The values of a flat column, or of a dictionary's entries: shifted
      // past the scale bits, into a buffer of the source's.
      const size_t count = vecs[i].dict_n ? vecs[i].dict_n : vecs[i].n;
      std::vector<int64_t> &out = src->shifted[i];
      out.resize(count);
      const auto *in = static_cast<const int64_t *>(vecs[i].values);
      for (size_t r = 0; r < count; ++r)
        out[r] = in[r] >> 5;
      batch.cols[i].values = out.data();
    }
    batch.dead = src->deleted.empty() ? nullptr : src->deleted.data();
    return 0;
  }
  catch(const pg_error_t &) { src->error->pg_error = true; }
  catch(...) { src->error->other = std::current_exception(); }
  return fx_set_error(FX_ERR_SOURCE, "reading the column store failed");
}

/*
 * Run f, the host's part of a call from fx. A PostgreSQL error, or any other
 * exception, must not unwind through fx: it is held in *error, and the result
 * is -1, which fails fx's call.
 */
template<class F> static int hold_error(source_error_t *error, F f) {
  try {
    pg_try_scope_t scope;
    f();
    return 0;
  }
  catch(const pg_error_t &) { error->pg_error = true; }
  catch(...) { error->other = std::current_exception(); }
  return -1;
}

/* The spill's grow: a file is to take bytes; temp_file_limit may refuse. */
static int fx_spill_grow(void *ctx, uint64_t bytes) {
  return hold_error(static_cast<spill_host_t *>(ctx)->error,
                    [bytes] { temp_files_grow(bytes); });
}

/* The spill's gone: a file was deleted; take back its bytes, and log it. It
 * must not fail: fx calls it as an error unwinds. */
static void fx_spill_gone(void *, const char *path, uint64_t bytes) {
  // ereport() ends with CHECK_FOR_INTERRUPTS(). Hold interrupts, or a cancel
  // or a timeout raised there is dropped below, and the statement runs on
  // (dg issue 145). It stays pending for fx's next check. An error resets
  // the count, so put it back as it was.
  const uint32 holdoff = InterruptHoldoffCount;
  InterruptHoldoffCount = holdoff + 1;
  try {
    pg_try_scope_t scope;
    temp_files_gone(path, bytes);
  }
  catch(...) {}
  InterruptHoldoffCount = holdoff;
}

/* The spill's check: a cancel or a timeout may stop the plan. */
static int fx_spill_check_interrupts(void *ctx) {
  return hold_error(static_cast<spill_host_t *>(ctx)->error,
                    [] { CHECK_FOR_INTERRUPTS(); });
}

/* The source's close: fx calls it once, when the execution ends. */
static void fx_sm_close(void *ctx) { delete static_cast<sm_source_t *>(ctx); }

/* Raise the error a source held, if any; the scan is then closed. */
static void rethrow_source_error(fx_run_t *run) {
  if (run->error.pg_error) {
    run->error.pg_error = false;
    pg_re_throw();
  }
  if (run->error.other) {
    std::exception_ptr err = run->error.other;
    run->error.other = nullptr;
    std::rethrow_exception(err);
  }
}

/* The SQLSTATE of a ty error that stopped a filter or an aggregate. */
static int sqlstate_of_ty(ty_errnum_t code) {
  switch (code) {
  case TY_ERR_RANGE:
  case TY_ERR_UNDERFLOW:
    return ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE;
  case TY_ERR_DIVZERO:
    return ERRCODE_DIVISION_BY_ZERO;
  default:
    return ERRCODE_INTERNAL_ERROR;
  }
}

/* Raise fx's error as PostgreSQL's, after the execution is closed. */
static void raise_fx_error(fx_run_t *run) {
  fx_close(run->exec);
  run->exec = nullptr;
  rethrow_source_error(run);
  // The only range error fx makes is a decimal's: say it as the operator of
  // decimal64 does.
  if (FX_ERR_EVAL == fx_errnum() && TY_ERR_RANGE == fx_errty())
    ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                    errmsg("numeric field overflow")));
  const int code = FX_ERR_EVAL == fx_errnum() ? sqlstate_of_ty(fx_errty())
                                              : ERRCODE_INTERNAL_ERROR;
  ereport(ERROR, (errcode(code), errmsg("fx: %s", fx_errmsg())));
}

/* The source of a table: an sm batch scan of the columns attnums, for this
 * statement's snapshot, pruned by the bounds. The scan counts its batches in
 * *batches. */
static sm_source_t *open_sm_source(fx_run_t *run, uint64 *batches, Relation rel,
                                   const List *attnum_list, const List *bounds,
                                   const std::vector<fx_type_t> &types = {},
                                   const List *text_cols = NIL) {
  std::vector<AttrNumber> attnums;
  foreach_int(attnum, attnum_list) attnums.push_back(attnum);
  auto *src =
      new sm_source_t{&run->error,
                      {smstore_begin_vec_scan(rel, attnums.data(),
                                              static_cast<int>(attnums.size()),
                                              bounds),
                       smstore_end_vec_scan},
                      std::vector<ty_chunk_vec_t>(attnums.size()),
                      std::vector<std::shared_ptr<const void>>(attnums.size()),
                      {},
                      batches};
  // A decimal64 column of sm holds its scale below its value; a text key is
  // numbered.
  src->d64.assign(attnums.size(), false);
  src->shifted.resize(attnums.size());
  src->text.assign(attnums.size(), false);
  src->interned.resize(attnums.size());
  for (interned_t &in : src->interned)
    in.bytes = &src->intern_bytes;
  src->numbers.resize(attnums.size());
  for (size_t i = 0; i < types.size() && i < attnums.size(); ++i)
    src->d64[i] = TY_EVAL_D64 == types[i];
  for (size_t i = 0; text_cols && i < attnums.size(); ++i)
    src->text[i] = 0 != list_nth_int(text_cols, static_cast<int>(i));
  return src;
}

/*
 * The bytes fx may take for a scan: work_mem times hash_mem_multiplier, the
 * budget of PostgreSQL's hash aggregate. A join aggregate has one budget for
 * the join and the aggregate over it, and so gives each half.
 */
static uint64_t scan_memory() {
  const double bytes =
      static_cast<double>(tcb->guc.work_mem) * tcb->guc.hash_mem_multiplier *
      1024.0;
  return static_cast<uint64_t>(bytes);
}

/* The spill fx is given: the groups, and the join's rows, that do not fit
 * memory go to files in the temporary directory, named as PostgreSQL's, so
 * that a restart removes any left. */
static fx_spill_t open_spill(fx_run_t *run) {
  char tmp_dir[MAXPGPATH];
  TempTablespacePath(tmp_dir, InvalidOid);
  run->spill.dir = tmp_dir;
  return {run->spill.dir.c_str(), PG_TEMP_FILE_PREFIX,       fx_spill_grow,
          fx_spill_gone,          fx_spill_check_interrupts, &run->spill};
}

/* Open fx over an sm scan of the plan's columns, for this statement's
 * snapshot. */
static void open_run(CustomScanState *scan, fx_run_t *run) {
  auto *plan = castNode(CustomScan, scan->ss.ps.plan);
  const char *text = strVal(linitial(plan->custom_private));
  fx_plan_t fx_plan;
  if (0 != fx_plan_compile(text, strlen(text), fx_plan))
    ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                    errmsg("fx plan: %s", fx_errmsg())));
  // The qual's column, strategy and constant, to prune row groups by.
  sm_source_t *src = open_sm_source(
      run, &reinterpret_cast<fx_state_t *>(scan)->batches,
      scan->ss.ss_currentRelation,
      static_cast<const List *>(lsecond(plan->custom_private)),
      static_cast<List *>(list_nth(plan->custom_private, 5)), fx_plan.columns,
      static_cast<const List *>(list_nth(plan->custom_private, 8)));
  run->source = src;
  fx_plan.memory_limit = scan_memory();
  fx_plan.spill = open_spill(run);
  // fx owns the source from this call, and closes it, on failure too.
  if (0 !=
      fx_open(fx_plan, fx_source_t{fx_sm_next, fx_sm_close, src}, run->exec))
    raise_fx_error(run);
}

/*
 * Where each part is in the custom_private of a scan of a join (the scan of
 * one table has its own list: text, columns, relid, map, keyed, bounds).
 * The join is two sm scans, each with the filter of its table as an fx
 * execution if the table has a filter, then fx's join of the two, then
 * fx's aggregate of the join's rows. The probe side is the bigger table.
 */
enum join_private_t {
  JP_TEXT,          /* String: the aggregate's plan, over the join's columns */
  JP_PROBE_ATTNUMS, /* int list: the attributes the probe table's scan reads */
  JP_BUILD_ATTNUMS, /* the same, of the build table */
  JP_MAP,           /* int list: the scan's column k is fx's column map[k] */
  JP_KEYED,         /* Integer: the aggregate has a key */
  JP_PROBE_BOUNDS,  /* the bounds of the probe table's quals, or NIL */
  JP_BUILD_BOUNDS,  /* the same, of the build table */
  JP_PROBE_TEXT,    /* String: the filter's plan of the probe table, or "" */
  JP_BUILD_TEXT,    /* the same, of the build table */
  JP_PROBE_TYPES,   /* int list: the type of each column the probe gives */
  JP_BUILD_TYPES,   /* the same, of the build table */
  JP_PROBE_KEYS,    /* int list: the join keys, as columns the probe gives */
  JP_BUILD_KEYS,    /* the same, of the build table */
  JP_PROBE_FIRST, /* Integer: the probe table is the lower in the range table */
  JP_LOWER_RELID, /* Integer: the lower table's index in the range table */
  JP_UPPER_RELID, /* the same, of the upper table */
  JP_COUNT
};

namespace {

  /*
   * A source that reads the results of another fx execution, a filter or the
   * join, as batches. It owns that execution.
   */
  struct fx_feed_t {
    source_error_t *error; /* the run's, which outlives the source */
    fx_stats_t *stats;     /* the node's: the close writes what fx did here */
    fx_exec_t *exec = nullptr;
    fx_join_t *join = nullptr; /* one of the two is set */
    fx_result_t result;        /* the batch given last */
  };

  /* Holds a source until fx takes it, and closes it if an error comes first. */
  struct source_guard_t {
    fx_source_t src{};

    /* Close the source if it was not handed to fx. */
    ~source_guard_t() {
      if (nullptr != src.close)
        src.close(src.ctx);
    }

    /* Hand the source to fx: the guard no longer closes it. */
    fx_source_t release() {
      const fx_source_t held = src;
      src = {};
      return held;
    }
  };

} // namespace

/* The feed's next: read the next result of the execution, and show it as a
 * batch. fx has set the error if the execution failed. It looks for a cancel
 * first: one batch read from a table can join to very many results. */
static int fx_feed_next(void *ctx, uint32_t max_n, fx_batch_t &batch) {
  auto *feed = static_cast<fx_feed_t *>(ctx);
  if (0 != hold_error(feed->error, [] { CHECK_FOR_INTERRUPTS(); }))
    return fx_set_error(FX_ERR_SOURCE, "the statement was interrupted");
  const int rc = nullptr != feed->exec ? fx_next(feed->exec, feed->result)
                                       : fx_join_next(feed->join, feed->result);
  if (0 != rc)
    return rc;
  const fx_result_t &r = feed->result;
  if (r.n > max_n || r.cols.size() != batch.cols.size())
    return fx_set_error(FX_ERR_INVALID, "the join's feed does not fit");
  batch.n = r.n;
  for (size_t i = 0; i < r.cols.size(); ++i)
    batch.cols[i] =
        ty_chunk_vec_t{r.n, r.cols[i].values, nullptr, 0, r.cols[i].flags};
  batch.dead = nullptr;
  return 0;
}

/* The feed's close: fx calls it once. It keeps the counts of the execution
 * under it, and closes that. */
static void fx_feed_close(void *ctx) {
  auto *feed = static_cast<fx_feed_t *>(ctx);
  if (nullptr != feed->exec)
    fx_exec_stats(feed->exec, *feed->stats);
  else
    fx_join_stats(feed->join, *feed->stats);
  fx_close(feed->exec);
  fx_join_close(feed->join);
  delete feed;
}

/*
 * The source of one table of a join: an sm scan of its columns. If the table
 * has a filter, fx runs it over the scan, and the source is that execution's
 * rows, whose counts go to *stats.
 */
static fx_source_t open_side(fx_run_t *run, uint64 *batches, fx_stats_t *stats,
                             Relation rel, const List *attnums,
                             const List *bounds, const char *text) {
  if ('\0' == *text)
    return {fx_sm_next, fx_sm_close,
            open_sm_source(run, batches, rel, attnums, bounds)};
  fx_plan_t side_plan;
  if (0 != fx_plan_compile(text, strlen(text), side_plan))
    ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                    errmsg("fx plan: %s", fx_errmsg())));
  sm_source_t *src = open_sm_source(run, batches, rel, attnums, bounds);
  auto feed = std::make_unique<fx_feed_t>(&run->error, stats);
  // fx owns the scan from this call, and closes it, on failure too.
  if (0 !=
      fx_open(side_plan, fx_source_t{fx_sm_next, fx_sm_close, src}, feed->exec))
    raise_fx_error(run);
  return {fx_feed_next, fx_feed_close, feed.release()};
}

/* The fx types in a list of the plan's private, as ints. */
static std::vector<fx_type_t> types_of(const List *l) {
  std::vector<fx_type_t> v;
  foreach_int(t, l) v.push_back(static_cast<fx_type_t>(t));
  return v;
}

/* The integers of a list of the plan's private. */
static std::vector<int32_t> ints_of(const List *l) {
  std::vector<int32_t> v;
  foreach_int(i, l) v.push_back(i);
  return v;
}

/* The places in the range table of the join's probe table and build table:
 * custom_relids lists the two tables in order, and the plan says which is the
 * probe. */
static void join_tables_of(const CustomScan *plan, Index &probe, Index &build) {
  const int lower = bms_next_member(plan->custom_relids, -1);
  const int upper = bms_next_member(plan->custom_relids, lower);
  const bool probe_first =
      0 != intVal(list_nth(plan->custom_private, JP_PROBE_FIRST));
  probe = probe_first ? lower : upper;
  build = probe_first ? upper : lower;
}

/*
 * Open fx over a join of two column store tables, for this statement's
 * snapshot.
 *
 * 1. Find the two tables in the range table: custom_relids lists them in
 *    order.
 * 2. Open the source of each: an sm scan, and the table's filter if it has
 *    one.
 * 3. Open fx's join of the two sources, as the plan says.
 * 4. Open fx's aggregate over the join's rows.
 */
static void open_join_run(CustomScanState *scan, fx_run_t *run) {
  auto *plan = castNode(CustomScan, scan->ss.ps.plan);
  const List *priv = plan->custom_private;
  auto *state = reinterpret_cast<fx_state_t *>(scan);
  uint64 *batches = &state->batches;
  auto text_of = [priv](int at) { return strVal(list_nth(priv, at)); };
  auto list_of = [priv](int at) {
    return static_cast<const List *>(list_nth(priv, at));
  };

  // 1.
  Index probe_rti, build_rti;
  join_tables_of(plan, probe_rti, build_rti);
  EState *estate = scan->ss.ps.state;
  Relation probe_rel = ExecGetRangeTableRelation(estate, probe_rti, false);
  Relation build_rel = ExecGetRangeTableRelation(estate, build_rti, false);

  // 2. A guard closes the first source if the second fails to open.
  source_guard_t probe, build;
  probe.src = open_side(run, batches, &state->probe, probe_rel,
                        list_of(JP_PROBE_ATTNUMS), list_of(JP_PROBE_BOUNDS),
                        text_of(JP_PROBE_TEXT));
  build.src = open_side(run, batches, &state->build, build_rel,
                        list_of(JP_BUILD_ATTNUMS), list_of(JP_BUILD_BOUNDS),
                        text_of(JP_BUILD_TEXT));

  // 3. Inner joins only, for now.
  fx_join_plan_t join_plan;
  join_plan.kind = FX_JOIN_INNER;
  join_plan.probe_columns = types_of(list_of(JP_PROBE_TYPES));
  join_plan.build_columns = types_of(list_of(JP_BUILD_TYPES));
  join_plan.probe_keys = ints_of(list_of(JP_PROBE_KEYS));
  join_plan.build_keys = ints_of(list_of(JP_BUILD_KEYS));
  join_plan.memory_limit = scan_memory() / 2;
  join_plan.spill = open_spill(run);
  auto feed = std::make_unique<fx_feed_t>(&run->error, &state->join);
  // fx owns both sources from this call, and closes them, on failure too.
  if (0 !=
      fx_join_open(join_plan, build.release(), probe.release(), feed->join))
    raise_fx_error(run);
  fx_source_t joined{fx_feed_next, fx_feed_close, feed.release()};

  // 4.
  const char *text = text_of(JP_TEXT);
  fx_plan_t agg_plan;
  if (0 != fx_plan_compile(text, strlen(text), agg_plan)) {
    fx_feed_close(joined.ctx);
    ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                    errmsg("fx plan: %s", fx_errmsg())));
  }
  agg_plan.memory_limit = scan_memory() / 2;
  agg_plan.spill = join_plan.spill;
  if (0 != fx_open(agg_plan, joined, run->exec))
    raise_fx_error(run);
}

/* Nothing opens until the first row is asked for. */
static void begin_fx(CustomScanState *, EState *, int) {}

/* Row i of an fx column, as a T. */
template<class T> static T value_at(const fx_out_col_t &col, uint32_t i) {
  T v;
  memcpy(&v, static_cast<const uint8_t *>(col.values) + i * sizeof(v),
         sizeof(v));
  return v;
}

/*
 * The datum of row i of an fx decimal column of scale, of the type typid the
 * scan's tuple has: a decimal64, by value, (value << 5) | scale; or a
 * decimal128, whose 16 bytes go to *wide, which the datum points to. The
 * sum of decimal64 values is a d128 of fx and a decimal128; their min and
 * max are a d64 and a decimal64.
 */
static Datum decimal_datum(const fx_out_col_t &col, uint32_t i, int scale,
                           Oid typid, decimal_t *wide) {
  __int128 v;
  if (TY_EVAL_D64 == col.type)
    v = value_at<int64>(col, i);
  else
    memcpy(&v, static_cast<const uint8_t *>(col.values) + i * sizeof(v),
           sizeof(v));
  if (DECIMAL64OID == typid)
    return Int64GetDatum((static_cast<int64>(v) << 5) | scale);
  decimal_set(wide, v, scale);
  return NumericGetDatum(wide);
}

/* The datum of row i of an fx column, by its type. */
static Datum value_datum(const fx_out_col_t &col, uint32_t i) {
  switch (col.type) {
  case TY_EVAL_I16:
    return Int16GetDatum(value_at<int16>(col, i));
  case TY_EVAL_I32:
    return Int32GetDatum(value_at<int32>(col, i));
  case TY_EVAL_I64:
    return Int64GetDatum(value_at<int64>(col, i));
  case TY_EVAL_F32:
    return Float4GetDatum(value_at<float>(col, i));
  case TY_EVAL_F64:
    return Float8GetDatum(value_at<double>(col, i));
  case TY_EVAL_BOOL:
    return BoolGetDatum(0 != value_at<uint8>(col, i));
  case TY_EVAL_D64:
  case TY_EVAL_D128:
    break; /* decimal_datum: it needs the scale */
  }
  ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                  errmsg("fx gave a type the scan does not know")));
  return 0;
}

/* The most bytes of a text key's value the scan gives a row: a column of 64
 * characters of up to 4 bytes each, and its header. */
constexpr size_t TEXT_KEY_MAX = 4 * 64 + VARHDRSZ;

/* What fill_slot reads besides the result: the plan's lists, the source whose
 * numbers name the text keys, and the memory a decimal's or a text's datum
 * points to, one place a column of the target. */
struct fill_t {
  const List *map;      /* the scan's column k is fx's column map[k] */
  const List *scales;   /* the scale of each fx column, or -1 */
  const List *counts;   /* the place of a mean's count, or -1, per column k */
  const List *text_out; /* a text key's plan column + 1, or 0, per fx column */
  sm_source_t *source;
  decimal_t *wide;
  char *text;
};

/* A text key's value, from its number id, as a varlena in the bytes at to. */
static Datum text_datum(sm_source_t *source, int column, int32_t id, char *to) {
  const std::string &v = source->interned[column].values.at(id);
  if (v.size() + VARHDRSZ > TEXT_KEY_MAX)
    ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                    errmsg("a key's value is too long")));
  SET_VARSIZE(to, v.size() + VARHDRSZ);
  memcpy(VARDATA(to), v.data(), v.size());
  return PointerGetDatum(to);
}

/* Store row i of result as a virtual tuple in slot: the scan's column k is
 * fx's column map[k]. */
static void fill_slot(TupleTableSlot *slot, const fx_result_t &result,
                      uint32_t i, const fill_t &f) {
  ExecClearTuple(slot);
  int k = 0;
  ListCell *lc;
  foreach (lc, f.map) {
    const int c = lfirst_int(lc);
    const fx_out_col_t &col = result.cols[c];
    const int count_col = f.counts ? list_nth_int(f.counts, k) : -1;
    slot->tts_isnull[k] = 0 != (col.flags[i] & TY_VEC_NULL);
    slot->tts_values[k] = 0;
    if (slot->tts_isnull[k]) {
      // no datum
    } else if (count_col >= 0) {
      // A mean: the sum over the count, as the aggregate divides them.
      const int64 n = value_at<int64>(result.cols[count_col], i);
      __int128 sum;
      memcpy(&sum, static_cast<const uint8_t *>(col.values) + i * sizeof(sum),
             sizeof(sum));
      if (0 == n)
        slot->tts_isnull[k] = true;
      else
        slot->tts_values[k] = NumericGetDatum(
            numeric_mean(sum, list_nth_int(f.scales, c), n, f.wide + k));
    } else if (TY_EVAL_D64 == col.type || TY_EVAL_D128 == col.type) {
      slot->tts_values[k] = decimal_datum(
          col, i, list_nth_int(f.scales, c),
          TupleDescAttr(slot->tts_tupleDescriptor, k)->atttypid, f.wide + k);
    } else if (f.text_out && list_nth_int(f.text_out, c) > 0) {
      slot->tts_values[k] =
          text_datum(f.source, list_nth_int(f.text_out, c) - 1,
                     value_at<int32>(col, i), f.text + k * TEXT_KEY_MAX);
    } else {
      slot->tts_values[k] = value_datum(col, i);
    }
    k++;
  }
  ExecStoreVirtualTuple(slot);
}

/* Project the scan's tuple if the node has a projection. */
static TupleTableSlot *project_fx(CustomScanState *scan, TupleTableSlot *slot) {
  if (scan->ss.ps.ps_ProjInfo) {
    scan->ss.ps.ps_ExprContext->ecxt_scantuple = slot;
    return ExecProject(scan->ss.ps.ps_ProjInfo);
  }
  return slot;
}

/*
 * Run fx to its end, and make the node's rows. The whole execution is in
 * this call: open, read, close. The owner releases it if an error leaves.
 * An aggregate without keys is one row, left in the slot; with keys, each
 * group's row goes into a tuplestore.
 */
static void run_fx(CustomScanState *scan, fx_state_t *state) {
  auto *plan = castNode(CustomScan, scan->ss.ps.plan);
  const List *map =
      static_cast<const List *>(list_nth(plan->custom_private, 3));
  const bool grouped = 0 != intVal(list_nth(plan->custom_private, 4));
  // The lists of a scan of one table (see add_fx_path): the scales of the
  // decimal columns of the result, a mean's count, and the text keys.
  fill_t fill{map, NIL, NIL, NIL, nullptr, nullptr, nullptr};
  if (0 != plan->scan.scanrelid) {
    fill.scales = static_cast<const List *>(list_nth(plan->custom_private, 6));
    fill.counts = static_cast<const List *>(list_nth(plan->custom_private, 7));
    fill.text_out =
        static_cast<const List *>(list_nth(plan->custom_private, 9));
  }
  // The bytes of each decimal and each text key a row has: the row is copied,
  // or given up, before the next is made.
  fill.wide = static_cast<decimal_t *>(
      palloc0(sizeof(decimal_t) * (list_length(map) + 1)));
  fill.text =
      static_cast<char *>(palloc0(TEXT_KEY_MAX * (list_length(map) + 1)));
  auto run = std::make_unique<fx_run_t>();
  state->batches = 0;
  state->agg = state->join = state->probe = state->build = {};
  if (0 == plan->scan.scanrelid)
    open_join_run(scan, run.get());
  else
    open_run(scan, run.get());

  TupleTableSlot *slot = scan->ss.ss_ScanTupleSlot;
  if (grouped)
    // Random access, so that a rescan can read the rows again.
    state->rows = tuplestore_begin_heap(true, false, tcb->guc.work_mem);
  fx_result_t result;
  int rc;
  while (0 == (rc = fx_next(run->exec, result))) {
    CHECK_FOR_INTERRUPTS();
    for (uint32_t i = 0; i < result.n; ++i) {
      fill.source = run->source;
      fill_slot(slot, result, i, fill);
      if (!grouped)
        break;
      tuplestore_puttupleslot(state->rows, slot);
    }
  }
  if (rc < 0)
    raise_fx_error(run.get());
  fx_exec_stats(run->exec, state->agg);
  // The sm scan is released here, before a row goes up.
  fx_close(run->exec);
  run->exec = nullptr;
}

/* Return the next row: the one of an aggregate, or the next group's. */
static TupleTableSlot *exec_fx(CustomScanState *scan) {
  auto *state = reinterpret_cast<fx_state_t *>(scan);
  TupleTableSlot *slot = scan->ss.ss_ScanTupleSlot;
  if (!state->done) {
    state->done = true;
    run_fx(scan, state);
    if (NULL == state->rows)
      return project_fx(scan, slot);
    // A tuplestore gives minimal tuples: the scan's slot is virtual.
    state->out = MakeSingleTupleTableSlot(slot->tts_tupleDescriptor,
                                          &TTSOpsMinimalTuple);
  } else if (NULL == state->rows) {
    return NULL;
  }
  if (!tuplestore_gettupleslot(state->rows, true, false, state->out))
    return NULL;
  return project_fx(scan, state->out);
}

/* Free the groups' rows, and so their file. */
static void end_fx(CustomScanState *scan) {
  auto *state = reinterpret_cast<fx_state_t *>(scan);
  if (state->out)
    ExecDropSingleTupleTableSlot(state->out);
  if (state->rows)
    tuplestore_end(state->rows);
  state->out = NULL;
  state->rows = NULL;
}

/* Show what an operator of fx spilled: in text, nothing if it did not. */
static void explain_spill(const char *what, const fx_stats_t &st,
                          ExplainState *es) {
  if (0 == st.spill_depth && EXPLAIN_FORMAT_TEXT == es->format)
    return;
  ExplainPropertyUInteger(psprintf("%s spilled rows", what), NULL,
                          st.spill_rows, es);
  ExplainPropertyUInteger(psprintf("%s spill size", what), "kB",
                          (st.spill_bytes + 1023) / 1024, es);
  ExplainPropertyUInteger(psprintf("%s spill depth", what), NULL,
                          st.spill_depth, es);
}

/*
 * Show the tables of a join, probe and build, and of EXPLAIN ANALYZE, what
 * the last run did: the batches the scan read, without the row groups it
 * prunes, and the rows through each operator of fx.
 */
static void explain_fx(CustomScanState *scan, List *, ExplainState *es) {
  auto *plan = castNode(CustomScan, scan->ss.ps.plan);
  if (0 == plan->scan.scanrelid) {
    Index probe, build;
    join_tables_of(plan, probe, build);
    EState *estate = scan->ss.ps.state;
    ExplainPropertyText("FX probe table",
                        get_rel_name(exec_rt_fetch(probe, estate)->relid), es);
    ExplainPropertyText("FX build table",
                        get_rel_name(exec_rt_fetch(build, estate)->relid), es);
  }
  if (!es->analyze)
    return;
  const auto *state = reinterpret_cast<fx_state_t *>(scan);
  ExplainPropertyUInteger("FX batches read", NULL, state->batches, es);
  const bool joins = 0 == plan->scan.scanrelid;
  if (joins) {
    ExplainPropertyUInteger("FX probe rows", NULL, state->join.rows_in, es);
    ExplainPropertyUInteger("FX build rows", NULL, state->join.build_rows, es);
  } else {
    ExplainPropertyUInteger("FX rows read", NULL, state->agg.rows_in, es);
  }
  ExplainPropertyUInteger("FX rows removed by filter", NULL,
                          state->agg.rows_removed + state->probe.rows_removed +
                              state->build.rows_removed,
                          es);
  if (joins)
    ExplainPropertyUInteger("FX joined rows", NULL, state->join.rows_out, es);
  if (0 != intVal(list_nth(plan->custom_private, 4)))
    ExplainPropertyUInteger("FX groups", NULL, state->agg.rows_out, es);
  if (joins)
    explain_spill("FX join", state->join, es);
  explain_spill("FX aggregate", state->agg, es);
}

/* A rescan gives the rows again: the groups' rows are kept, an aggregate's
 * one row is made again. */
static void rescan_fx(CustomScanState *scan) {
  auto *state = reinterpret_cast<fx_state_t *>(scan);
  if (state->rows)
    tuplestore_rescan(state->rows);
  else
    state->done = false;
}

static const CustomExecMethods exec_methods{
    .CustomName = "FX colstore aggregate",
    .BeginCustomScan = begin_fx,
    .ExecCustomScan = exec_fx,
    .EndCustomScan = end_fx,
    .ReScanCustomScan = rescan_fx,
    .ExplainCustomScan = explain_fx,
};

/* The same, of an aggregate over a join: only its name differs. */
static const CustomExecMethods exec_join_methods{
    .CustomName = "FX colstore join aggregate",
    .BeginCustomScan = begin_fx,
    .ExecCustomScan = exec_fx,
    .EndCustomScan = end_fx,
    .ReScanCustomScan = rescan_fx,
    .ExplainCustomScan = explain_fx,
};

/* Allocate the node's executor state: a scan of a join has no one table. */
static Node *create_fx_state(CustomScan *cscan) {
  auto *state = static_cast<fx_state_t *>(palloc0(sizeof(fx_state_t)));
  NodeSetTag(&state->scan, T_CustomScanState);
  state->scan.methods =
      0 == cscan->scan.scanrelid ? &exec_join_methods : &exec_methods;
  return reinterpret_cast<Node *>(state);
}

static const CustomScanMethods scan_methods{"FX colstore aggregate",
                                            create_fx_state};
static const CustomScanMethods scan_join_methods{"FX colstore join aggregate",
                                                 create_fx_state};

/* Plan the aggregate as a custom scan over one base relation. */
static Plan *plan_fx(PlannerInfo *, RelOptInfo *, CustomPath *path, List *tlist,
                     List *, List *) {
  auto *plan = makeNode(CustomScan);
  plan->scan.scanrelid = intVal(lthird(path->custom_private));
  plan->scan.plan.targetlist = tlist;
  plan->custom_scan_tlist = list_copy(tlist);
  plan->custom_private = path->custom_private;
  plan->methods = &scan_methods;
  if (NULL == GetCustomScanMethods(scan_methods.CustomName, true))
    RegisterCustomScanMethods(&scan_methods);
  return &plan->scan.plan;
}

static const CustomPathMethods path_methods{"FX colstore aggregate", plan_fx,
                                            NULL};

/* Plan the aggregate over a join of two tables as a custom scan of no one
 * table. */
static Plan *plan_fx_join(PlannerInfo *, RelOptInfo *, CustomPath *path,
                          List *tlist, List *, List *) {
  auto *plan = makeNode(CustomScan);
  plan->scan.scanrelid = 0;
  plan->scan.plan.targetlist = tlist;
  plan->custom_scan_tlist = list_copy(tlist);
  plan->custom_private = path->custom_private;
  // The upper path's parent has no relids: the plan names the two tables, and
  // setrefs.c renumbers them with the range table.
  plan->custom_relids =
      bms_add_member(bms_make_singleton(intVal(
                         list_nth(path->custom_private, JP_LOWER_RELID))),
                     intVal(list_nth(path->custom_private, JP_UPPER_RELID)));
  plan->methods = &scan_join_methods;
  if (NULL == GetCustomScanMethods(scan_join_methods.CustomName, true))
    RegisterCustomScanMethods(&scan_join_methods);
  return &plan->scan.plan;
}

static const CustomPathMethods join_path_methods{"FX colstore join aggregate",
                                                 plan_fx_join, NULL};

/* A column the scan reads: its number, and fx's type of it. A column that
 * only a filter reads is not one the plan's rows have (out). */
struct scan_col_t {
  AttrNumber attnum;
  fx_type_t type;
  bool out = true;
  bool text = false; /* a text key: fx has its values' ids, as an i32 */
};

/* What the plan's text is made of while the planner reads the query. */
struct plan_text_t {
  Index relid;
  std::vector<scan_col_t> cols; /* the plan's columns, in order */
  List *bounds = NIL;           /* see add_bound() */
  /* The calcs: the program text of each, whose name is "e" and its place. */
  std::vector<std::string> calcs;

  /* The name of a calc of this program text, as a new one if it is new. */
  std::string use_calc(const std::string &program) {
    for (size_t i = 0; i < calcs.size(); ++i) {
      if (calcs[i] == program)
        return "e" + std::to_string(i);
    }
    calcs.push_back(program);
    return "e" + std::to_string(calcs.size() - 1);
  }

  /* The place of column attnum in the plan: it is added if new, and is a
   * column of the plan's rows too, if out. */
  size_t use_index(AttrNumber attnum, fx_type_t type, bool out = true,
                   bool text = false) {
    for (size_t i = 0; i < cols.size(); ++i) {
      if (cols[i].attnum == attnum) {
        cols[i].out = cols[i].out || out;
        return i;
      }
    }
    cols.push_back({attnum, type, out, text});
    return cols.size() - 1;
  }

  /* The plan's name for column attnum: it is added to the plan if new. */
  std::string use(AttrNumber attnum, fx_type_t type, bool text = false) {
    return "c" + std::to_string(use_index(attnum, type, true, text));
  }
};

/* fx's type of a PostgreSQL type, if it has one. */
static bool fx_type_of(Oid typid, fx_type_t &type) {
  switch (typid) {
  case INT2OID:
    type = TY_EVAL_I16;
    return true;
  case INT4OID:
    type = TY_EVAL_I32;
    return true;
  case INT8OID:
    type = TY_EVAL_I64;
    return true;
  case FLOAT4OID:
    type = TY_EVAL_F32;
    return true;
  case FLOAT8OID:
    type = TY_EVAL_F64;
    return true;
  case BOOLOID:
    type = TY_EVAL_BOOL;
    return true;
  }
  return false;
}

/* The name of a type in the plan's text. */
static const char *type_name(fx_type_t type) {
  switch (type) {
  case TY_EVAL_I16:
    return "i16";
  case TY_EVAL_I32:
    return "i32";
  case TY_EVAL_I64:
    return "i64";
  case TY_EVAL_F32:
    return "f32";
  case TY_EVAL_F64:
    return "f64";
  case TY_EVAL_BOOL:
    return "bool";
  case TY_EVAL_D64:
    return "d64";
  case TY_EVAL_D128:
    return "d128";
  }
  return "";
}

/* Whether e is a Var of the relation's column of a type fx has; its number
 * and type go to attnum and type. */
static bool column_of(Node *e, Index relid, AttrNumber &attnum,
                      fx_type_t &type) {
  if (!IsA(e, Var))
    return false;
  auto *var = castNode(Var, e);
  if (var->varno != static_cast<int>(relid) || 0 != var->varlevelsup ||
      var->varattno <= 0 || !fx_type_of(var->vartype, type))
    return false;
  attnum = var->varattno;
  return true;
}

/*
 * The name fx gives an integer comparison, or NULL if opno is none. The
 * btree strategy that prunes row groups, or 0 for "not equal", which
 * prunes none, goes to strategy.
 */
static const char *compare_name(Oid opno, int &strategy) {
  strategy = get_op_opfamily_strategy(opno, INTEGER_BTREE_FAM_OID);
  switch (strategy) {
  case BTLessStrategyNumber:
    return "lt";
  case BTLessEqualStrategyNumber:
    return "le";
  case BTEqualStrategyNumber:
    return "eq";
  case BTGreaterEqualStrategyNumber:
    return "ge";
  case BTGreaterStrategyNumber:
    return "gt";
  }
  // "Not equal" is in no btree strategy: it is the negator of one.
  const Oid negator = get_negator(opno);
  if (InvalidOid != negator &&
      BTEqualStrategyNumber ==
          get_op_opfamily_strategy(negator, INTEGER_BTREE_FAM_OID)) {
    strategy = 0;
    return "ne";
  }
  return NULL;
}

/* The value of an integer constant, if it is one that fits fx's type. */
static bool int_constant(const Const *c, fx_type_t type, int64 &v) {
  if (c->constisnull)
    return false;
  switch (c->consttype) {
  case INT2OID:
    v = DatumGetInt16(c->constvalue);
    break;
  case INT4OID:
    v = DatumGetInt32(c->constvalue);
    break;
  case INT8OID:
    v = DatumGetInt64(c->constvalue);
    break;
  default:
    return false;
  }
  // A constant past the column's range is a different comparison.
  switch (type) {
  case TY_EVAL_I16:
    return v >= PG_INT16_MIN && v <= PG_INT16_MAX;
  case TY_EVAL_I32:
    return v >= PG_INT32_MIN && v <= PG_INT32_MAX;
  case TY_EVAL_I64:
    return true;
  default:
    return false;
  }
}

/*
 * Add to p a bound for the scan to prune row groups by: list_make3(attnum,
 * strategy, a Const of int8 or of decimal64). Strategy 0 gives none.
 */
static void add_bound(plan_text_t &p, AttrNumber attnum, int strategy,
                      Const *value) {
  if (0 != strategy)
    p.bounds = lappend(p.bounds, list_make3(makeInteger(attnum),
                                            makeInteger(strategy), value));
}

/* A Const of int8, of the value of a bound. */
static Const *int8_const(int64 v) {
  return makeConst(INT8OID, -1, InvalidOid, sizeof(int64), Int64GetDatum(v),
                   false, true);
}

/*
 * Write the clause for one qual, an integer column against an integer
 * constant, or return false. A bound of the qual goes to p, for the scan to
 * prune row groups by. A float's constant has no text, so there is no
 * clause on one.
 */
static bool int_qual(OpExpr *op, Index relid, plan_text_t &p,
                     std::string &clause) {
  AttrNumber attnum;
  fx_type_t type;
  int64 v;
  int strategy;
  const char *name;
  if (2 != list_length(op->args) ||
      !column_of(static_cast<Node *>(linitial(op->args)), relid, attnum,
                 type) ||
      !IsA(lsecond(op->args), Const) ||
      !int_constant(lsecond_node(Const, op->args), type, v) ||
      NULL == (name = compare_name(op->opno, strategy)))
    return false;
  const std::string col =
      "c" + std::to_string(p.use_index(attnum, type, false));
  clause = "(cmp." + std::string(name) + "." + type_name(type) + ".vs " + col +
           " " + std::to_string(v) + ")";
  add_bound(p, attnum, strategy, int8_const(v));
  return true;
}

/*
 * Write the filter clause for the one qual, an integer column against an
 * integer constant, or leave text alone if none (a join's table).
 */
static bool filter_text(RelOptInfo *input, PlannerInfo *root, plan_text_t &p,
                        std::string &text) {
  if (NIL == input->baserestrictinfo)
    return true;
  auto *rte = planner_rt_fetch(input->relid, root);
  auto *rinfo = linitial_node(RestrictInfo, input->baserestrictinfo);
  if (1 != list_length(input->baserestrictinfo) || rte->securityQuals ||
      rinfo->security_level || !IsA(rinfo->clause, OpExpr))
    return false;
  std::string clause;
  if (!int_qual(castNode(OpExpr, rinfo->clause), input->relid, p, clause))
    return false;
  text += " (filter " + clause + ")";
  return true;
}

/*
 * Decimals and dates (the translator of one table's scan).
 *
 * A decimal64 column has a scale, in its typmod, that every value of it
 * has: fx's d64 is the value alone, and the translator keeps the scale, as
 * the expression's static type. An expression of decimals is a ty program,
 * which is exact or an error as decimal64's operators are: the sum or
 * difference of two scales is of the larger scale, the product of the sum of
 * them. A difference of scales is made up by a multiplication by a power of
 * ten, and only where the digits cannot pass 17, so that the program fails
 * on a row only where decimal64's operator does. Where the translator is not
 * sure, it declines, and PostgreSQL's executor runs the statement.
 */

/* An expression translated: its ty text, fx's type, and for a decimal64 its
 * scale and the most digits a value has. A constant has its value too. */
struct xe_t {
  std::string text;
  fx_type_t type = TY_EVAL_D64;
  int scale = -1;
  int digits = 0;
  bool is_column = false;
  bool is_const = false;
  bool is_text = false;
  int64 value = 0;
};

/* The most digits of a decimal64. */
constexpr int DEC64_DIGITS = 17;

/* The number of decimal digits of |v|, at least 1. */
static int digits_of(int64 v) {
  int n = 1;
  uint64 u = v < 0 ? 0 - static_cast<uint64>(v) : static_cast<uint64>(v);
  while (u >= 10) {
    u /= 10;
    ++n;
  }
  return n;
}

/* 10^k, for k up to 17. */
static int64 pow10_of(int k) {
  int64 v = 1;
  while (k-- > 0)
    v *= 10;
  return v;
}

/* The constant v at scale, as an expression: a scalar of ty's. */
static xe_t const_xe(int64 v, int scale) {
  xe_t x;
  x.text = std::to_string(v);
  x.scale = scale;
  x.digits = digits_of(v);
  x.is_const = true;
  x.value = v;
  return x;
}

/* Whether e is a Var of the relation's column of a type the translator
 * knows: fx's types, a date as an int4 (days), and a decimal64 whose typmod
 * gives its scale. Its name in the plan is made, and its type, scale and
 * digits go to out. */
static bool column_xe(Node *e, plan_text_t &p, xe_t &out,
                      bool allow_text = false) {
  if (!IsA(e, Var))
    return false;
  auto *var = castNode(Var, e);
  if (var->varno != static_cast<int>(p.relid) || 0 != var->varlevelsup ||
      var->varattno <= 0)
    return false;
  fx_type_t type;
  int scale = -1, digits = 0;
  bool text = false;
  if (BPCHAROID == var->vartype || VARCHAROID == var->vartype) {
    // A key of char(n) or varchar(n) of at most 64 characters, whose values
    // are equal where their bytes are (a deterministic collation): the scan
    // gives fx a number for each distinct value.
    if (!allow_text || var->vartypmod < static_cast<int32>(VARHDRSZ) ||
        var->vartypmod - VARHDRSZ > 64 ||
        !get_collation_isdeterministic(var->varcollid))
      return false;
    type = TY_EVAL_I32;
    text = true;
  } else if (DECIMAL64OID == var->vartype) {
    // A column's typmod is its precision and scale; without one, no scale.
    if (!is_valid_numeric_typmod(var->vartypmod))
      return false;
    digits = numeric_typmod_precision(var->vartypmod);
    scale = numeric_typmod_scale(var->vartypmod);
    if (digits > DEC64_DIGITS || scale < 0 || scale > digits)
      return false;
    type = TY_EVAL_D64;
  } else if (DATEOID == var->vartype) {
    type = TY_EVAL_I32;
  } else if (!fx_type_of(var->vartype, type)) {
    return false;
  }
  out = xe_t{};
  out.type = type;
  out.scale = scale;
  out.digits = digits;
  out.is_column = true;
  out.is_text = text;
  out.text = p.use(var->varattno, type, text);
  return true;
}

/* The attribute number of a Var. */
static AttrNumber attnum_of(Node *e) { return castNode(Var, e)->varattno; }

/* Make x of a smaller scale into one of scale to, exactly: a constant is
 * multiplied now; a column's values by a ty product that cannot pass 17
 * digits. Returns false if it cannot be shown to fit. */
static bool rescale(xe_t &x, int to) {
  const int k = to - x.scale;
  if (k < 0 || k > DEC64_DIGITS)
    return false;
  if (0 == k)
    return true;
  if (x.is_const) {
    int64 v;
    if (__builtin_mul_overflow(x.value, pow10_of(k), &v) ||
        digits_of(v) > DEC64_DIGITS)
      return false;
    x = const_xe(v, to);
    return true;
  }
  if (x.digits + k > DEC64_DIGITS)
    return false;
  x.text = "(mul.d64.vs " + x.text + " " + std::to_string(pow10_of(k)) + ")";
  x.digits += k;
  x.scale = to;
  x.is_column = false;
  return true;
}

/*
 * Translate a decimal64 expression: a column, a constant, or the sum,
 * difference or product of two (arith says whether those are allowed).
 */
static bool decimal_xe(Node *e, plan_text_t &p, bool arith, xe_t &out) {
  if (IsA(e, Const)) {
    auto *c = castNode(Const, e);
    if (c->constisnull || DECIMAL64OID != c->consttype)
      return false;
    // A decimal64 datum is (value << 5) | scale.
    const int64 w = DatumGetInt64(c->constvalue);
    out = const_xe(w >> 5, static_cast<int>(w & 31));
    return out.scale <= DEC64_DIGITS;
  }
  if (IsA(e, Var))
    return column_xe(e, p, out) && TY_EVAL_D64 == out.type;
  if (!arith || !IsA(e, OpExpr))
    return false;
  auto *op = castNode(OpExpr, e);
  if (2 != list_length(op->args) || DECIMAL64OID != op->opresulttype)
    return false;
  const char *name;
  switch (op->opfuncid) {
  case F_DECIMAL64_ADD:
    name = "add";
    break;
  case F_DECIMAL64_SUB:
    name = "sub";
    break;
  case F_DECIMAL64_MUL:
    name = "mul";
    break;
  default:
    return false;
  }
  xe_t a, b;
  if (!decimal_xe(static_cast<Node *>(linitial(op->args)), p, true, a) ||
      !decimal_xe(static_cast<Node *>(lsecond(op->args)), p, true, b))
    return false;
  // Two constants would have been folded by the planner.
  if (a.is_const && b.is_const)
    return false;
  int scale, digits;
  if (0 == strcmp(name, "mul")) {
    scale = a.scale + b.scale;
    digits = std::min(DEC64_DIGITS, a.digits + b.digits);
    if (scale > DEC64_DIGITS)
      return false;
  } else {
    scale = std::max(a.scale, b.scale);
    if (!rescale(a, scale) || !rescale(b, scale))
      return false;
    digits = std::min(DEC64_DIGITS, std::max(a.digits, b.digits) + 1);
  }
  out = xe_t{};
  // The shape: a constant is a scalar, on either side.
  const char *shape = a.is_const ? "sv" : b.is_const ? "vs" : "vv";
  out.text = "(" + std::string(name) + ".d64." + shape + " " + a.text + " " +
             b.text + ")";
  out.scale = scale;
  out.digits = digits;
  return true;
}

/* The compare of an operator between two types of the btree families: its
 * type, or COMPARE_INVALID. left and right are the operator's declared
 * types. */
static CompareType compare_of(Oid opno, Oid left, Oid right) {
  CompareType found = COMPARE_INVALID;
  ListCell *lc;
  foreach (lc, get_op_index_interpretation(opno)) {
    auto *i = static_cast<OpIndexInterpretation *>(lfirst(lc));
    if (i->oplefttype != left || i->oprighttype != right)
      continue;
    switch (i->cmptype) {
    case COMPARE_LT:
    case COMPARE_LE:
    case COMPARE_EQ:
    case COMPARE_GE:
    case COMPARE_GT:
    case COMPARE_NE:
      found = i->cmptype;
      break;
    default:
      break;
    }
    if (COMPARE_INVALID != found)
      break;
  }
  return found;
}

/* The name of a compare in ty's text, and its btree strategy (0 for "not
 * equal", which prunes no row group). */
static const char *compare_text(CompareType t, int &strategy) {
  switch (t) {
  case COMPARE_LT:
    strategy = BTLessStrategyNumber;
    return "lt";
  case COMPARE_LE:
    strategy = BTLessEqualStrategyNumber;
    return "le";
  case COMPARE_EQ:
    strategy = BTEqualStrategyNumber;
    return "eq";
  case COMPARE_GE:
    strategy = BTGreaterEqualStrategyNumber;
    return "ge";
  case COMPARE_GT:
    strategy = BTGreaterStrategyNumber;
    return "gt";
  case COMPARE_NE:
    strategy = 0;
    return "ne";
  default:
    break;
  }
  return NULL;
}

/* Write the clause for a decimal64 column against a decimal64 constant at
 * any scale, and give p its bound, or return false. */
static bool decimal_qual(OpExpr *op, plan_text_t &p, std::string &clause) {
  int strategy;
  const char *name;
  xe_t l, rhs;
  if (2 != list_length(op->args) ||
      !decimal_xe(static_cast<Node *>(linitial(op->args)), p, false, l) ||
      !l.is_column ||
      !decimal_xe(static_cast<Node *>(lsecond(op->args)), p, false, rhs) ||
      !rhs.is_const ||
      NULL == (name = compare_text(
                   compare_of(op->opno, DECIMAL64OID, DECIMAL64OID), strategy)))
    return false;
  const int scale = std::max(l.scale, rhs.scale);
  if (!rescale(l, scale) || !rescale(rhs, scale))
    return false;
  clause =
      "(cmp." + std::string(name) + ".d64.vs " + l.text + " " + rhs.text + ")";
  // The constant as it is: the scan moves it to the column's scale.
  add_bound(p, castNode(Var, linitial(op->args))->varattno, strategy,
            castNode(Const, lsecond(op->args)));
  return true;
}

/* The floor of a / b for b > 0. */
static int64 floor_div(int64 a, int64 b) {
  int64 q = a / b;
  return (a % b < 0) ? q - 1 : q;
}

/*
 * Write the clause for a date column against a date or a timestamp
 * constant, or return false. A date is its days; a timestamp is made a
 * number of days that keeps the answer: a date is below a timestamp if it is
 * below the day at or after it, and so on. A bound of the day goes to p,
 * for the scan to prune row groups by.
 */
static bool date_qual(OpExpr *op, plan_text_t &p, std::string &clause) {
  xe_t l;
  if (2 != list_length(op->args) ||
      !column_xe(static_cast<Node *>(linitial(op->args)), p, l) ||
      TY_EVAL_I32 != l.type || -1 != l.scale || !IsA(lsecond(op->args), Const))
    return false;
  const Var *var = castNode(Var, linitial(op->args));
  if (DATEOID != var->vartype)
    return false;
  auto *c = lsecond_node(Const, op->args);
  if (c->constisnull)
    return false;
  int64 day;
  CompareType cmp;
  if (DATEOID == c->consttype) {
    cmp = compare_of(op->opno, DATEOID, DATEOID);
    day = DatumGetDateADT(c->constvalue);
  } else if (TIMESTAMPOID == c->consttype) {
    cmp = compare_of(op->opno, DATEOID, TIMESTAMPOID);
    const Timestamp t = DatumGetInt64(c->constvalue);
    if (TIMESTAMP_NOT_FINITE(t))
      return false;
    const int64 fl = floor_div(t, USECS_PER_DAY);
    const bool part = t != fl * USECS_PER_DAY;
    switch (cmp) {
    case COMPARE_LT:
    case COMPARE_GE:
      day = fl + (part ? 1 : 0);
      break;
    case COMPARE_LE:
    case COMPARE_GT:
      day = fl;
      break;
    case COMPARE_EQ:
      if (part)
        return false;
      day = fl;
      break;
    default:
      return false;
    }
  } else {
    return false;
  }
  int strategy;
  const char *name = compare_text(cmp, strategy);
  if (NULL == name || day < PG_INT32_MIN || day > PG_INT32_MAX)
    return false;
  clause = "(cmp." + std::string(name) + ".i32.vs " + l.text + " " +
           std::to_string(day) + ")";
  add_bound(p, var->varattno, strategy, int8_const(day));
  return true;
}

/*
 * Write the filter of one table's scan: all its quals, each an integer, a
 * decimal or a date column against a constant, joined by AND. Returns false
 * if a qual is another kind. A qual that could fail on a row has no clause
 * here: the clauses of these three kinds cannot fail, so ty computes them on
 * every row, whatever the order PostgreSQL would take.
 */
static bool where_text(RelOptInfo *input, PlannerInfo *root, plan_text_t &p,
                       std::string &text) {
  if (NIL == input->baserestrictinfo)
    return true;
  if (planner_rt_fetch(input->relid, root)->securityQuals)
    return false;
  std::string all;
  ListCell *lc;
  foreach (lc, input->baserestrictinfo) {
    auto *rinfo = lfirst_node(RestrictInfo, lc);
    if (rinfo->security_level || !IsA(rinfo->clause, OpExpr))
      return false;
    auto *op = castNode(OpExpr, rinfo->clause);
    std::string clause;
    if (!int_qual(op, input->relid, p, clause) && !date_qual(op, p, clause) &&
        !decimal_qual(op, p, clause))
      return false;
    all = all.empty() ? clause : "(and.bool.vv " + all + " " + clause + ")";
  }
  text += " (filter " + all + ")";
  return true;
}

/*
 * Write one aggregate of the target, or say it is not one fx runs. resolve
 * gives the plan's name of an expression, its type and, of a decimal, its
 * scale, or false if the expression is not one of the plan's tables. A
 * decimal aggregate is of a decimal64: its sum is a decimal128 and fx's d128,
 * its min and max a decimal64; scale is the result's, or -1 for no decimal.
 */
template<class R> static bool
agg_text(Node *expr, R &&resolve, std::string &text, int &scale, bool &is_avg) {
  scale = -1;
  is_avg = false;
  if (!IsA(expr, Aggref))
    return false;
  auto *agg = castNode(Aggref, expr);
  if (agg->aggfilter || agg->aggdistinct || agg->aggorder ||
      AGGKIND_NORMAL != agg->aggkind || 0 != agg->agglevelsup)
    return false;
  if (F_COUNT_ == agg->aggfnoid && agg->aggstar) {
    text += " (count)";
    return true;
  }
  // The sum of an int8 is a numeric, and of a float is the float's own
  // addition in row order: fx has neither.
  const char *name = NULL;
  bool decimal = false;
  switch (agg->aggfnoid) {
  case F_COUNT_ANY:
    name = "count";
    break;
  case F_SUM_INT2:
  case F_SUM_INT4:
    name = "sum";
    break;
  case F_SUM_DECIMAL64:
    name = "sum";
    decimal = true;
    break;
  case F_AVG_DECIMAL64:
    // The mean of decimal64 values is their sum over their count: fx gives
    // both, and the scan divides them as the aggregate does.
    name = "avg";
    decimal = true;
    break;
  case F_MIN_INT2:
  case F_MIN_INT4:
  case F_MIN_INT8:
  case F_MIN_FLOAT4:
  case F_MIN_FLOAT8:
    name = "min";
    break;
  case F_MIN_DECIMAL64:
    name = "min";
    decimal = true;
    break;
  case F_MAX_INT2:
  case F_MAX_INT4:
  case F_MAX_INT8:
  case F_MAX_FLOAT4:
  case F_MAX_FLOAT8:
    name = "max";
    break;
  case F_MAX_DECIMAL64:
    name = "max";
    decimal = true;
    break;
  default:
    return false;
  }
  if (1 != list_length(agg->args))
    return false;
  Node *arg =
      reinterpret_cast<Node *>(linitial_node(TargetEntry, agg->args)->expr);
  std::string column;
  fx_type_t type;
  int arg_scale;
  // A decimal64 is the argument of a decimal aggregate, or of count, which
  // counts any value; sum, min and max of the other types take no decimal.
  const bool counting = 0 == strcmp(name, "count");
  if (!resolve(arg, column, type, arg_scale) ||
      (decimal && TY_EVAL_D64 != type) ||
      (!decimal && !counting && TY_EVAL_D64 == type))
    return false;
  if (decimal)
    scale = arg_scale;
  if (0 == strcmp(name, "avg")) {
    is_avg = true;
    text += " (sum " + column + ") (count " + column + ")";
    return true;
  }
  text += " (" + std::string(name) + " " + column + ")";
  return true;
}

/*
 * Whether the one GROUP BY item of query is a column of the plan's tables
 * (resolve, as for agg_text) whose type can be a key: an integer or a bool,
 * as fx has no key of a float. Then set key to its Var, and name to its name
 * in the plan.
 */
template<class R> static bool group_key(Query *query, R &&resolve,
                                        const Var *&key, std::string &name) {
  int scale;
  if (1 != list_length(query->groupClause))
    return false;
  auto *sgc = linitial_node(SortGroupClause, query->groupClause);
  auto *tle = get_sortgroupclause_tle(sgc, query->targetList);
  fx_type_t type;
  if (!resolve(reinterpret_cast<Node *>(tle->expr), name, type, scale) ||
      TY_EVAL_F32 == type || TY_EVAL_F64 == type || TY_EVAL_D64 == type ||
      !IsA(tle->expr, Var))
    return false;
  key = castNode(Var, tle->expr);
  return true;
}

/* Whether the query is one the fx path may take, apart from its tables: a
 * plain SELECT whose upper rel grouped has aggregates to compute. */
static bool plain_query(PlannerInfo *root, RelOptInfo *grouped) {
  Query *query = root->parse;
  return 1 == root->query_level && CMD_SELECT == query->commandType &&
         !query->hasRowSecurity && !query->hasModifyingCTE &&
         !query->hasSubLinks && !query->hasTargetSRFs &&
         NIL == query->rowMarks && NIL == query->groupingSets &&
         NULL == query->havingQual && NIL == query->distinctClause &&
         !query->hasWindowFuncs && !root->hasPseudoConstantQuals &&
         NIL != grouped->reltarget->exprs;
}

/* Whether a table is one the fx path may read: a column store table that is
 * no inheritance parent, with no row security or sampling. */
static bool plain_table(PlannerInfo *root, RelOptInfo *rel) {
  if (RELOPT_BASEREL != rel->reloptkind || !rel->sm_columnar)
    return false;
  auto *rte = planner_rt_fetch(rel->relid, root);
  // An inheritance parent counts its children too: the scan reads one table.
  return !(rte->inh || rte->securityQuals || rte->tablesample);
}

/*
 * fx's CPU cost, as a share of what PostgreSQL's executor is charged for the
 * same rows. On 1,000,000 rows fx took 0.09 of the time for one sum, and 0.23
 * for six aggregates of six columns. The lower one is taken, as the cost of
 * reading each column comes on top.
 */
constexpr double FX_CPU_SHARE = 0.1;

/* The bytes of a value of a column that the scan reads. */
static double width_of(Oid relid, const scan_col_t &col) {
  if (col.text)
    return get_attavgwidth(relid, col.attnum);
  switch (col.type) {
  case TY_EVAL_BOOL:
    return 1;
  case TY_EVAL_I16:
    return 2;
  case TY_EVAL_I32:
  case TY_EVAL_F32:
    return 4;
  default:
    return 8;
  }
}

/* The bytes of a row of the columns of p: those the scan reads, or, if out,
 * those its rows have after the filter. */
static double row_width(PlannerInfo *root, const plan_text_t &p, bool out) {
  const Oid relid = planner_rt_fetch(p.relid, root)->relid;
  double width = 0;
  for (const scan_col_t &c : p.cols) {
    if (c.out || !out)
      width += width_of(relid, c);
  }
  return width;
}

/*
 * The cost of an sm scan of the columns of p, and of the table's quals: the
 * pages of those columns alone, not compressed, and at most the table's. The
 * row groups that the quals' bounds skip are counted, as cost_seqscan()
 * counts them.
 */
static Cost scan_cost(PlannerInfo *root, const RelOptInfo *rel,
                      const plan_text_t &p) {
  const double pages = Min(static_cast<double>(rel->pages),
                           rel->tuples * row_width(root, p, false) / BLCKSZ);
  const QualCost &quals = rel->baserestrictcost;
  return tcb->guc.seq_page_cost * pages + quals.startup +
         FX_CPU_SHARE * (tcb->guc.cpu_tuple_cost + quals.per_tuple) *
             rel->tuples;
}

/*
 * The cost of fx's spill, of rows of width bytes, when what it keeps needs
 * need bytes and may take memory: the rows with no place in memory are
 * written and read once for each level of 16 files.
 */
static Cost spill_cost(double need, double memory, double rows, double width) {
  if (need <= memory)
    return 0;
  const double levels = ceil(log(need / memory) / log(16.0));
  const double pages = rows * (1 - memory / need) * width / BLCKSZ;
  return 2 * levels * pages * tcb->guc.seq_page_cost;
}

/* The bytes of a row that fx keeps in a hash table, past its values: its
 * hash, and two 8-byte entries of the table, which is half full. */
constexpr double HASH_ROW_OVERHEAD = 24;

/* The bytes of the cell of an aggregate, in a group. */
constexpr double AGG_CELL_BYTES = 24;

/* What an aggregate reads, for its cost. */
struct fx_input_t {
  Cost cost;     /* of making the rows */
  double rows;   /* the rows */
  double width;  /* the bytes of a row */
  double memory; /* the bytes that the groups may take */
};

/*
 * The CustomPath of an aggregate, with the private list the executor reads,
 * as an upper path of grouped. fx reads its input to the end, and makes the
 * rows of all the groups, before it gives the first.
 */
static void add_fx_path(PlannerInfo *root, RelOptInfo *grouped,
                        const fx_input_t &input,
                        const AggClauseCosts *agg_costs, double num_groups,
                        int aggs, List *priv,
                        const CustomPathMethods *methods) {
  const int keys = list_length(root->parse->groupClause);
  const Cost per_row =
      agg_costs->transCost.per_tuple + tcb->guc.cpu_operator_cost * keys;
  const double group_bytes =
      8.0 * keys + AGG_CELL_BYTES * aggs + HASH_ROW_OVERHEAD;
  auto *path = makeNode(CustomPath);
  path->path.pathtype = T_CustomScan;
  path->path.parent = grouped;
  path->path.pathtarget = grouped->reltarget;
  path->path.rows = num_groups;
  path->path.startup_cost = input.cost + agg_costs->transCost.startup +
                            agg_costs->finalCost.startup +
                            FX_CPU_SHARE * per_row * input.rows +
                            agg_costs->finalCost.per_tuple * num_groups;
  if (keys > 0)
    path->path.startup_cost += spill_cost(
        num_groups * group_bytes, input.memory, input.rows, input.width);
  path->path.total_cost =
      path->path.startup_cost + tcb->guc.cpu_tuple_cost * num_groups;
  path->custom_private = priv;
  path->methods = methods;
  add_path(grouped, &path->path);
}

/* The conjuncts of qual, a list of them or an AND, added to out. */
static void conjuncts_of(Node *qual, List *&out) {
  if (NULL == qual)
    return;
  if (IsA(qual, List) || is_andclause(qual)) {
    ListCell *lc;
    foreach (lc, IsA(qual, List) ? castNode(List, qual)
                                 : castNode(BoolExpr, qual)->args)
      conjuncts_of(static_cast<Node *>(lfirst(lc)), out);
    return;
  }
  out = lappend(out, qual);
}

/* Whether item, of a FROM list, is tables joined by inner joins alone. Count
 * the tables in tables, and put the join conditions in conjuncts. */
static bool inner_join_of(Node *item, int &tables, List *&conjuncts) {
  if (IsA(item, RangeTblRef)) {
    ++tables;
    return true;
  }
  if (!IsA(item, JoinExpr))
    return false;
  auto *join = castNode(JoinExpr, item);
  if (JOIN_INNER != join->jointype)
    return false;
  conjuncts_of(join->quals, conjuncts);
  return inner_join_of(join->larg, tables, conjuncts) &&
         inner_join_of(join->rarg, tables, conjuncts);
}

/* Whether the range table has two tables, those of relids, and nothing but
 * the entries of a join or of GROUP BY. */
static bool two_tables(Query *query, const Bitmapset *relids) {
  int tables = 0, rti = 0;
  ListCell *lc;
  foreach (lc, query->rtable) {
    auto *rte = lfirst_node(RangeTblEntry, lc);
    ++rti;
    if (RTE_RELATION == rte->rtekind) {
      if (!bms_is_member(rti, relids))
        return false;
      ++tables;
    } else if (RTE_JOIN != rte->rtekind && RTE_GROUP != rte->rtekind) {
      return false;
    }
  }
  return 2 == tables;
}

/* A table of a join, as the plan reads it. */
struct join_side_t {
  RelOptInfo *rel;
  plan_text_t p;
  std::string filter;       /* the filter's clause of the plan's text, or "" */
  std::vector<size_t> keys; /* the join keys, as places in p.cols */

  /* The place of the columns the plan's rows have, among those the scan reads:
   * -1 for a column that only the filter reads. */
  std::vector<int> out_places() const {
    std::vector<int> places(p.cols.size(), -1);
    int n = 0;
    for (size_t i = 0; i < p.cols.size(); ++i) {
      if (p.cols[i].out)
        places[i] = n++;
    }
    return places;
  }
};

/* The name of a column of a join's plan: the table's, p or b, and the place of
 * the column among the table's columns. */
static std::string join_column(int side, size_t i) {
  return (0 == side ? "p" : "b") + std::to_string(i);
}

/* The text of the fx plan that gives the rows of a table that has a filter:
 * the scan's columns, the filter, and the columns the join reads. */
static std::string side_text(const join_side_t &side) {
  std::string decl, out;
  for (size_t i = 0; i < side.p.cols.size(); ++i) {
    const std::string name = "c" + std::to_string(i);
    decl += (0 == i ? "" : " ") + name + ":" + type_name(side.p.cols[i].type);
    if (side.p.cols[i].out)
      out += " " + name;
  }
  return "(plan [" + decl + "]" + side.filter + " (out" + out + "))";
}

/* The attributes a table's scan reads, as the executor's list. */
static List *attnums_of(const join_side_t &side) {
  List *attnums = NIL;
  for (const scan_col_t &c : side.p.cols)
    attnums = lappend_int(attnums, c.attnum);
  return attnums;
}

/* The types of the columns a table's plan gives, as the executor's list. */
static List *out_types_of(const join_side_t &side) {
  List *types = NIL;
  for (const scan_col_t &c : side.p.cols) {
    if (c.out)
      types = lappend_int(types, c.type);
  }
  return types;
}

/*
 * Offer the fx path for an aggregate of the columns of two column store
 * tables joined on equal integer columns:
 *
 *   SELECT [k,] count(*), sum(c), ...
 *   FROM a JOIN b ON a.x = b.y [AND ...] [WHERE qual on a, qual on b]
 *   [GROUP BY k]
 *
 * with the same aggregates, quals and key as for one table, the columns of
 * either table, and inner joins alone. The bigger table, by the planner's
 * estimate, is the probe side.
 *
 * 1. Check the query, and that the two tables are plain column store tables.
 * 2. Split the conditions of the join and of WHERE into the equalities of a
 *    column of each table, the keys, and the quals of one table, which the
 *    planner has moved to the table's restrictions.
 * 3. Write each table's filter, if it has one.
 * 4. Write the aggregates over the join's columns: the probe table's, then
 *    the build table's.
 * 5. Add up the cost: the two scans, the hash table of the build rows, a probe
 *    for each probe row, the rows of the join, and the spill of both tables.
 */
static void add_join_path(PlannerInfo *root, RelOptInfo *input,
                          RelOptInfo *grouped, const AggClauseCosts *agg_costs,
                          double num_groups) {
  Query *query = root->parse;
  // 1.
  if (!plain_query(root, grouped) || NIL != root->join_info_list ||
      NIL != root->placeholder_list || root->hasLateralRTEs ||
      2 != bms_num_members(input->relids) || !two_tables(query, input->relids))
    return;
  const int lower = bms_next_member(input->relids, -1);
  const int upper = bms_next_member(input->relids, lower);
  RelOptInfo *lower_rel = find_base_rel(root, lower);
  RelOptInfo *upper_rel = find_base_rel(root, upper);
  if (!plain_table(root, lower_rel) || !plain_table(root, upper_rel))
    return;
  const bool probe_first = lower_rel->rows >= upper_rel->rows;
  join_side_t sides[2] = {{probe_first ? lower_rel : upper_rel,
                           {static_cast<Index>(probe_first ? lower : upper)}},
                          {probe_first ? upper_rel : lower_rel,
                           {static_cast<Index>(probe_first ? upper : lower)}}};

  // 2.
  List *conjuncts = NIL;
  int tables = 0;
  ListCell *lc;
  foreach (lc, query->jointree->fromlist)
    if (!inner_join_of(static_cast<Node *>(lfirst(lc)), tables, conjuncts))
      return;
  conjuncts_of(query->jointree->quals, conjuncts);
  if (2 != tables)
    return;
  std::vector<std::pair<const Var *, const Var *>> keys; /* probe, build */
  foreach (lc, conjuncts) {
    auto *clause = static_cast<Node *>(lfirst(lc));
    if (IsA(clause, OpExpr)) {
      auto *op = castNode(OpExpr, clause);
      if (2 == list_length(op->args) && IsA(linitial(op->args), Var) &&
          IsA(lsecond(op->args), Var) &&
          BTEqualStrategyNumber ==
              get_op_opfamily_strategy(op->opno, INTEGER_BTREE_FAM_OID)) {
        auto *a = castNode(Var, linitial(op->args));
        auto *b = castNode(Var, lsecond(op->args));
        const bool ab = a->varno == static_cast<int>(sides[0].p.relid) &&
                        b->varno == static_cast<int>(sides[1].p.relid);
        const bool ba = b->varno == static_cast<int>(sides[0].p.relid) &&
                        a->varno == static_cast<int>(sides[1].p.relid);
        if (ab || ba) {
          fx_type_t ta, tb;
          // Two integer columns of one type: fx has no key of two types.
          if (0 != a->varlevelsup || 0 != b->varlevelsup || a->varattno <= 0 ||
              b->varattno <= 0 || !fx_type_of(a->vartype, ta) ||
              !fx_type_of(b->vartype, tb) || ta != tb || TY_EVAL_F32 == ta ||
              TY_EVAL_F64 == ta || TY_EVAL_BOOL == ta)
            return;
          keys.push_back(ab ? std::make_pair(a, b) : std::make_pair(b, a));
          continue;
        }
      }
    }
    // Any other condition is of one table, and the planner has made it a
    // restriction of that table, which filter_text reads; or it is not.
    Bitmapset *vars = pull_varnos(root, clause);
    if (BMS_SINGLETON != bms_membership(vars) ||
        !bms_is_subset(vars, input->relids))
      return;
  }
  if (keys.empty())
    return;

  // 3.
  for (join_side_t &side : sides) {
    if (!filter_text(side.rel, root, side.p, side.filter))
      return;
  }
  for (const auto &k : keys) {
    fx_type_t type;
    fx_type_of(k.first->vartype, type);
    sides[0].keys.push_back(sides[0].p.use_index(k.first->varattno, type));
    sides[1].keys.push_back(sides[1].p.use_index(k.second->varattno, type));
  }

  // 4. A column of the target is of either table.
  auto resolve = [&](Node *e, std::string &name, fx_type_t &type, int &scale) {
    AttrNumber attnum;
    scale = -1;
    for (int s = 0; s < 2; ++s) {
      if (column_of(e, sides[s].p.relid, attnum, type)) {
        name = join_column(s, sides[s].p.use_index(attnum, type));
        return true;
      }
    }
    return false;
  };
  const bool keyed = NIL != query->groupClause;
  std::string clauses;
  const Var *key = nullptr;
  if (keyed) {
    std::string key_name;
    if (!group_key(query, resolve, key, key_name))
      return;
    clauses += " (group [" + key_name + "]";
  } else {
    clauses += " (agg";
  }
  List *map = NIL;
  int aggs = 0;
  foreach (lc, grouped->reltarget->exprs) {
    auto *e = static_cast<Node *>(lfirst(lc));
    if (keyed && !IsA(e, Aggref)) {
      // A column of the target that is not an aggregate is the key.
      if (!IsA(e, Var) || castNode(Var, e)->varno != key->varno ||
          castNode(Var, e)->varattno != key->varattno ||
          0 != castNode(Var, e)->varlevelsup)
        return;
      map = lappend_int(map, 0);
      continue;
    }
    int scale;
    bool is_avg;
    if (!agg_text(e, resolve, clauses, scale, is_avg) || scale >= 0 || is_avg)
      return;
    map = lappend_int(map, (keyed ? 1 : 0) + aggs++);
  }

  // The aggregate's plan reads the join's columns: the probe's, the build's.
  std::string text = "(plan [";
  bool first = true;
  for (int s = 0; s < 2; ++s) {
    for (size_t i = 0; i < sides[s].p.cols.size(); ++i) {
      if (!sides[s].p.cols[i].out)
        continue;
      text += (first ? "" : " ") + join_column(s, i) + ":" +
              type_name(sides[s].p.cols[i].type);
      first = false;
    }
  }
  text += "]" + clauses + "))";

  List *priv = NIL;
  priv = lappend(priv, makeString(pstrdup(text.c_str()))); /* JP_TEXT */
  priv = lappend(priv, attnums_of(sides[0])); /* JP_PROBE_ATTNUMS */
  priv = lappend(priv, attnums_of(sides[1])); /* JP_BUILD_ATTNUMS */
  priv = lappend(priv, map);                  /* JP_MAP */
  priv = lappend(priv, makeInteger(keyed));   /* JP_KEYED */
  priv = lappend(priv, sides[0].p.bounds);    /* JP_PROBE_BOUNDS */
  priv = lappend(priv, sides[1].p.bounds);    /* JP_BUILD_BOUNDS */
  for (const join_side_t &side : sides)       /* JP_*_TEXT */
    priv =
        lappend(priv, makeString(pstrdup(
                          side.filter.empty() ? "" : side_text(side).c_str())));
  priv = lappend(priv, out_types_of(sides[0])); /* JP_PROBE_TYPES */
  priv = lappend(priv, out_types_of(sides[1])); /* JP_BUILD_TYPES */
  for (const join_side_t &side : sides) {       /* JP_*_KEYS */
    List *places = NIL;
    const std::vector<int> out = side.out_places();
    for (size_t k : side.keys)
      places = lappend_int(places, out[k]);
    priv = lappend(priv, places);
  }
  priv = lappend(priv, makeInteger(probe_first)); /* JP_PROBE_FIRST */
  priv = lappend(priv, makeInteger(lower));       /* JP_LOWER_RELID */
  priv = lappend(priv, makeInteger(upper));       /* JP_UPPER_RELID */

  // 5.
  const double probe_rows = sides[0].rel->rows, build_rows = sides[1].rel->rows;
  const double probe_width = row_width(root, sides[0].p, true);
  const double build_width = row_width(root, sides[1].p, true);
  const double memory = scan_memory() / 2;
  const double build_bytes = build_rows * (build_width + HASH_ROW_OVERHEAD);
  Cost cost = scan_cost(root, sides[0].rel, sides[0].p) +
              scan_cost(root, sides[1].rel, sides[1].p);
  cost += FX_CPU_SHARE * (tcb->guc.cpu_operator_cost * keys.size() *
                              (probe_rows + build_rows) +
                          tcb->guc.cpu_tuple_cost * (build_rows + input->rows));
  cost += spill_cost(build_bytes, memory, build_rows, build_width) +
          spill_cost(build_bytes, memory, probe_rows, probe_width);
  add_fx_path(root, grouped,
              {cost, input->rows, probe_width + build_width, memory}, agg_costs,
              num_groups, aggs, priv, &join_path_methods);
}

/*
 * Whether the column of var has few distinct values, by the statistics: the
 * scan keeps each value of a text key once in memory, so a key of a million
 * values stays on PostgreSQL's executor, and so does a column with no
 * statistics yet.
 */
static bool few_values(PlannerInfo *root, const Var *var) {
  VariableStatData vardata;
  bool is_default;
  examine_variable(root,
                   const_cast<Node *>(reinterpret_cast<const Node *>(var)), 0,
                   &vardata);
  const double n = get_variable_numdistinct(&vardata, &is_default);
  ReleaseVariableStats(vardata);
  return !is_default && n <= 100000;
}

/* Offer the fx path for an aggregate of columns of a column store table,
 * grouped by one of them or not; or of two tables joined. */
void dg_add_fx_path(PlannerInfo *root, RelOptInfo *input, RelOptInfo *grouped,
                    const AggClauseCosts *agg_costs, double num_groups) {
  if (RELOPT_JOINREL == input->reloptkind) {
    add_join_path(root, input, grouped, agg_costs, num_groups);
    return;
  }
  Query *query = root->parse;
  if (!plain_query(root, grouped) || RELOPT_BASEREL != input->reloptkind ||
      !input->sm_columnar ||
      // GROUP BY adds an entry for its output to the range table.
      (query->hasGroupRTE ? 2 : 1) != list_length(query->rtable))
    return;
  if (!plain_table(root, input))
    return;

  // The plan's text for fx: calcs, a filter, then the aggregates. With keys,
  // fx gives the keys and then the aggregates: map says where each column of
  // the scan's target comes from.
  const bool keyed = NIL != query->groupClause;
  plan_text_t p{input->relid};
  // A column, or a decimal expression, which is a calc: a column fx makes.
  auto resolve = [&](Node *e, std::string &name, fx_type_t &type, int &scale) {
    xe_t x;
    if (IsA(e, Var)) {
      if (!column_xe(e, p, x))
        return false;
    } else if (!decimal_xe(e, p, true, x)) {
      return false;
    }
    // A constant alone is a scalar, and a calc is a vector.
    if (x.is_const)
      x.text = "(splat.d64 " + x.text + ")";
    type = x.type;
    scale = x.scale;
    name = x.is_column ? x.text : p.use_calc(x.text);
    return true;
  };
  std::string clauses;
  if (!where_text(input, root, p, clauses))
    return;
  // The keys, in the order of GROUP BY; what fx gives for each, and the
  // plan's column of a text key (a place + 1), or 0.
  std::vector<const Var *> keys;
  List *scales = NIL;
  List *text_out = NIL;
  ListCell *lc;
  if (keyed) {
    std::string names;
    foreach (lc, query->groupClause) {
      auto *sgc = lfirst_node(SortGroupClause, lc);
      Node *expr = reinterpret_cast<Node *>(
          get_sortgroupclause_tle(sgc, query->targetList)->expr);
      xe_t x;
      // A key is a column of a type fx can hash: not a float or a decimal.
      if (!IsA(expr, Var) || !column_xe(expr, p, x, true) ||
          TY_EVAL_F32 == x.type || TY_EVAL_F64 == x.type ||
          TY_EVAL_D64 == x.type)
        return;
      if (x.is_text && !few_values(root, castNode(Var, expr)))
        return;
      keys.push_back(castNode(Var, expr));
      names += (names.empty() ? "" : " ") + x.text;
      scales = lappend_int(scales, -1);
      text_out = lappend_int(
          text_out,
          x.is_text ? 1 + static_cast<int>(p.use_index(attnum_of(expr),
                                                       TY_EVAL_I32, true, true))
                    : 0);
    }
    clauses += " (group [" + names + "]";
  } else {
    clauses += " (agg";
  }
  const int nkeys = static_cast<int>(keys.size());
  List *map = NIL;
  // The place of a mean's count, for each column of the target: or -1.
  List *counts = NIL;
  int aggs = 0;
  foreach (lc, grouped->reltarget->exprs) {
    auto *e = static_cast<Node *>(lfirst(lc));
    if (keyed && !IsA(e, Aggref)) {
      // A column of the target that is not an aggregate is a key.
      if (!IsA(e, Var))
        return;
      int at = -1;
      for (int k = 0; k < nkeys; ++k) {
        if (attnum_of(e) == keys[k]->varattno &&
            castNode(Var, e)->varno == keys[k]->varno)
          at = k;
      }
      if (at < 0)
        return;
      map = lappend_int(map, at);
      counts = lappend_int(counts, -1);
      continue;
    }
    int scale;
    bool is_avg;
    if (!agg_text(e, resolve, clauses, scale, is_avg))
      return;
    map = lappend_int(map, nkeys + aggs);
    counts = lappend_int(counts, is_avg ? nkeys + aggs + 1 : -1);
    scales = lappend_int(scales, scale);
    text_out = lappend_int(text_out, 0);
    ++aggs;
    if (is_avg) {
      scales = lappend_int(scales, -1);
      text_out = lappend_int(text_out, 0);
      ++aggs;
    }
  }
  // With no column named, there is nothing to scan.
  if (p.cols.empty())
    return;
  std::string text = "(plan [";
  List *attnums = NIL;
  List *text_cols = NIL;
  for (size_t i = 0; i < p.cols.size(); ++i) {
    text += (0 == i ? "c" : " c") + std::to_string(i) + ":" +
            type_name(p.cols[i].type);
    attnums = lappend_int(attnums, p.cols[i].attnum);
    text_cols = lappend_int(text_cols, p.cols[i].text);
  }
  text += "]";
  for (size_t i = 0; i < p.calcs.size(); ++i)
    text += " (calc e" + std::to_string(i) + " " + p.calcs[i] + ")";
  text += clauses + "))";

  List *priv = list_make5(makeString(pstrdup(text.c_str())), attnums,
                          makeInteger(input->relid), map, makeInteger(keyed));
  priv = lappend(priv, p.bounds);  /* the bounds */
  priv = lappend(priv, scales);    /* the scale of each fx column */
  priv = lappend(priv, counts);    /* a mean's count, for each target column */
  priv = lappend(priv, text_cols); /* a text key, for each plan column */
  priv = lappend(priv, text_out);  /* a text key, for each fx column */
  add_fx_path(root, grouped,
              {scan_cost(root, input, p), input->rows, row_width(root, p, true),
               static_cast<double>(scan_memory())},
              agg_costs, num_groups, aggs, priv, &path_methods);
}
