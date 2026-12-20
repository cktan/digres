/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_scan.c -- run an aggregate of columns of a column store table on fx
 * (../../../../../fx/FX_DESIGN.md), the columnar executor.
 *
 * The planner offers this path, and prefers it, when the query is
 *
 *   SELECT count(*), count(c), sum(c), min(c), max(c), ...
 *   FROM t [WHERE w <op> const]
 *
 * or, with a key,
 *
 *   SELECT k, count(*), sum(c), ... FROM t [WHERE w <op> const] GROUP BY k
 *
 * where k is an int2, int4, int8 or bool column, w an integer column, c
 * a column of one of those types or float4 or float8 (but sum is of an
 * int2 or int4 alone), and the columns may differ. It writes the plan's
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
 */
#include "postgres.h"

#include <exception>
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
#include "utils/rel.h"
#include "utils/tuplestore.h"

namespace {

  /* An error raised by the source, held until fx has returned. */
  struct source_error_t {
    bool pg_error = false;
    std::exception_ptr other;
  };

  /* The source: sm's batch scan of the plan's columns. */
  struct sm_source_t {
    source_error_t *error; /* the execution's, which outlives the source */
    std::unique_ptr<sm_vec_scan_t, decltype(&smstore_end_vec_scan)> scan;
    std::vector<ty_chunk_vec_t> vecs; /* a vector for each column */
    /* What keeps each vector's buffers alive. */
    std::vector<std::shared_ptr<const void>> owners;
    std::vector<bool> deleted;
    std::vector<uint8_t> dead;
    uint64_t *batches; /* the node's count of the batches read */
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
    for (size_t i = 0; i < vecs.size(); ++i)
      batch.cols[i] = vecs[i];
    batch.dead = nullptr;
    if (!src->deleted.empty()) {
      src->dead.assign(batch.n, 0);
      for (uint32_t i = 0; i < batch.n; ++i)
        src->dead[i] = src->deleted[i];
      batch.dead = src->dead.data();
    }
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
  try {
    pg_try_scope_t scope;
    temp_files_gone(path, bytes);
  }
  catch(...) {}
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
  const int code = FX_ERR_EVAL == fx_errnum() ? sqlstate_of_ty(fx_errty())
                                              : ERRCODE_INTERNAL_ERROR;
  ereport(ERROR, (errcode(code), errmsg("fx: %s", fx_errmsg())));
}

/* The datum of the bound's constant v, for a column of type typid. */
static Datum bound_datum(Oid typid, int64 v) {
  switch (typid) {
  case INT2OID:
    return Int16GetDatum(static_cast<int16>(v));
  case INT4OID:
    return Int32GetDatum(static_cast<int32>(v));
  }
  return Int64GetDatum(v);
}

/*
 * The bound of a qual, to prune row groups by, from the plan's private
 * list: the column, the btree strategy and the value as a datum of the
 * column's type. A NIL list is no bound, and the column 0.
 */
static void read_bound(Relation rel, const List *bound, AttrNumber &attnum,
                       int &strategy, Datum &value) {
  attnum = 0;
  strategy = 0;
  value = 0;
  if (NIL == bound)
    return;
  attnum = intVal(linitial(bound));
  strategy = intVal(lsecond(bound));
  value =
      bound_datum(TupleDescAttr(RelationGetDescr(rel), attnum - 1)->atttypid,
                  DatumGetInt64(lthird_node(Const, bound)->constvalue));
}

/* The source of a table: an sm batch scan of the columns attnums, for this
 * statement's snapshot, pruned by the bound. The scan counts its batches in
 * *batches. */
static sm_source_t *open_sm_source(fx_run_t *run, uint64 *batches, Relation rel,
                                   const List *attnum_list, const List *bound) {
  std::vector<AttrNumber> attnums;
  foreach_int(attnum, attnum_list) attnums.push_back(attnum);
  AttrNumber bound_attnum;
  int strategy;
  Datum value;
  read_bound(rel, bound, bound_attnum, strategy, value);
  return new sm_source_t{
      &run->error,
      {smstore_begin_vec_scan(rel, attnums.data(),
                              static_cast<int>(attnums.size()), bound_attnum,
                              strategy, value),
       smstore_end_vec_scan},
      std::vector<ty_chunk_vec_t>(attnums.size()),
      std::vector<std::shared_ptr<const void>>(attnums.size()),
      {},
      {},
      batches};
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
  sm_source_t *src =
      open_sm_source(run, &reinterpret_cast<fx_state_t *>(scan)->batches,
                     scan->ss.ss_currentRelation,
                     static_cast<const List *>(lsecond(plan->custom_private)),
                     static_cast<List *>(list_nth(plan->custom_private, 5)));
  fx_plan.spill = open_spill(run);
  // fx owns the source from this call, and closes it, on failure too.
  if (0 !=
      fx_open(fx_plan, fx_source_t{fx_sm_next, fx_sm_close, src}, run->exec))
    raise_fx_error(run);
}

/*
 * Where each part is in the custom_private of a scan of a join (the scan of
 * one table has its own list: text, columns, relid, map, keyed, bound).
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
  JP_PROBE_BOUND,   /* the bound of the probe table's qual, or NIL */
  JP_BUILD_BOUND,   /* the same, of the build table */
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

/* The feed's close: fx calls it once. It closes the execution under it. */
static void fx_feed_close(void *ctx) {
  auto *feed = static_cast<fx_feed_t *>(ctx);
  fx_close(feed->exec);
  fx_join_close(feed->join);
  delete feed;
}

/*
 * The source of one table of a join: an sm scan of its columns. If the table
 * has a filter, fx runs it over the scan, and the source is that execution's
 * rows.
 */
static fx_source_t open_side(fx_run_t *run, uint64 *batches, Relation rel,
                             const List *attnums, const List *bound,
                             const char *text) {
  if ('\0' == *text)
    return {fx_sm_next, fx_sm_close,
            open_sm_source(run, batches, rel, attnums, bound)};
  fx_plan_t side_plan;
  if (0 != fx_plan_compile(text, strlen(text), side_plan))
    ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                    errmsg("fx plan: %s", fx_errmsg())));
  sm_source_t *src = open_sm_source(run, batches, rel, attnums, bound);
  auto feed = std::make_unique<fx_feed_t>(&run->error);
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
  uint64 *batches = &reinterpret_cast<fx_state_t *>(scan)->batches;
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
  probe.src = open_side(run, batches, probe_rel, list_of(JP_PROBE_ATTNUMS),
                        list_of(JP_PROBE_BOUND), text_of(JP_PROBE_TEXT));
  build.src = open_side(run, batches, build_rel, list_of(JP_BUILD_ATTNUMS),
                        list_of(JP_BUILD_BOUND), text_of(JP_BUILD_TEXT));

  // 3. Inner joins only, for now.
  fx_join_plan_t join_plan;
  join_plan.kind = FX_JOIN_INNER;
  join_plan.probe_columns = types_of(list_of(JP_PROBE_TYPES));
  join_plan.build_columns = types_of(list_of(JP_BUILD_TYPES));
  join_plan.probe_keys = ints_of(list_of(JP_PROBE_KEYS));
  join_plan.build_keys = ints_of(list_of(JP_BUILD_KEYS));
  join_plan.spill = open_spill(run);
  auto feed = std::make_unique<fx_feed_t>(&run->error);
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
  }
  ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                  errmsg("fx gave a type the scan does not know")));
  return 0;
}

/* Store row i of result as a virtual tuple in slot: the scan's column k is
 * fx's column map[k]. */
static void fill_slot(TupleTableSlot *slot, const fx_result_t &result,
                      uint32_t i, const List *map) {
  ExecClearTuple(slot);
  int k = 0;
  ListCell *lc;
  foreach (lc, map) {
    const fx_out_col_t &col = result.cols[lfirst_int(lc)];
    slot->tts_isnull[k] = 0 != (col.flags[i] & TY_VEC_NULL);
    slot->tts_values[k] = 0;
    if (!slot->tts_isnull[k])
      slot->tts_values[k] = value_datum(col, i);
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
  auto run = std::make_unique<fx_run_t>();
  state->batches = 0;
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
      fill_slot(slot, result, i, map);
      if (!grouped)
        break;
      tuplestore_puttupleslot(state->rows, slot);
    }
  }
  if (rc < 0)
    raise_fx_error(run.get());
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

/* Show the tables of a join, probe and build, and how many batches the scan
 * read: row groups it prunes are not read. */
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
  if (es->analyze)
    ExplainPropertyUInteger("FX batches read", NULL,
                            reinterpret_cast<fx_state_t *>(scan)->batches, es);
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
};

/* What the plan's text is made of while the planner reads the query. */
struct plan_text_t {
  Index relid;
  std::vector<scan_col_t> cols; /* the plan's columns, in order */
  List *bound = NIL;            /* see filter_text */

  /* The place of column attnum in the plan: it is added if new, and is a
   * column of the plan's rows too, if out. */
  size_t use_index(AttrNumber attnum, fx_type_t type, bool out = true) {
    for (size_t i = 0; i < cols.size(); ++i) {
      if (cols[i].attnum == attnum) {
        cols[i].out = cols[i].out || out;
        return i;
      }
    }
    cols.push_back({attnum, type, out});
    return cols.size() - 1;
  }

  /* The plan's name for column attnum: it is added to the plan if new. */
  std::string use(AttrNumber attnum, fx_type_t type) {
    return "c" + std::to_string(use_index(attnum, type));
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
 * Write the filter clause for the one qual, an integer column against an
 * integer constant, or leave text alone if none. The qual's column,
 * strategy and constant go to p.bound, for the scan to prune row groups by:
 * list_make3(attnum, strategy, a Const of int8), or NIL for none. A float's
 * constant has no text, so there is no filter on one.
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
  auto *op = castNode(OpExpr, rinfo->clause);
  AttrNumber attnum;
  fx_type_t type;
  int64 v;
  int strategy;
  const char *name;
  if (2 != list_length(op->args) ||
      !column_of(static_cast<Node *>(linitial(op->args)), input->relid, attnum,
                 type) ||
      !IsA(lsecond(op->args), Const) ||
      !int_constant(lsecond_node(Const, op->args), type, v) ||
      NULL == (name = compare_name(op->opno, strategy)))
    return false;
  const std::string col =
      "c" + std::to_string(p.use_index(attnum, type, false));
  const std::string tn = type_name(type);
  text += " (filter (cmp." + std::string(name) + "." + tn + ".v " + col +
          " (splat." + tn + " " + std::to_string(v) + ")))";
  if (0 != strategy)
    p.bound = list_make3(makeInteger(attnum), makeInteger(strategy),
                         makeConst(INT8OID, -1, InvalidOid, sizeof(int64),
                                   Int64GetDatum(v), false, true));
  return true;
}

/*
 * Write one aggregate of the target, or say it is not one fx runs. resolve
 * gives the plan's name of a column and its type, or false if the expression
 * is not a column of the plan's tables.
 */
template<class R> static bool agg_text(Node *expr, R &&resolve,
                                       std::string &text) {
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
  switch (agg->aggfnoid) {
  case F_COUNT_ANY:
    name = "count";
    break;
  case F_SUM_INT2:
  case F_SUM_INT4:
    name = "sum";
    break;
  case F_MIN_INT2:
  case F_MIN_INT4:
  case F_MIN_INT8:
  case F_MIN_FLOAT4:
  case F_MIN_FLOAT8:
    name = "min";
    break;
  case F_MAX_INT2:
  case F_MAX_INT4:
  case F_MAX_INT8:
  case F_MAX_FLOAT4:
  case F_MAX_FLOAT8:
    name = "max";
    break;
  default:
    return false;
  }
  std::string column;
  fx_type_t type;
  if (1 != list_length(agg->args) ||
      !resolve(
          reinterpret_cast<Node *>(linitial_node(TargetEntry, agg->args)->expr),
          column, type))
    return false;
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
  if (1 != list_length(query->groupClause))
    return false;
  auto *sgc = linitial_node(SortGroupClause, query->groupClause);
  auto *tle = get_sortgroupclause_tle(sgc, query->targetList);
  fx_type_t type;
  if (!resolve(reinterpret_cast<Node *>(tle->expr), name, type) ||
      TY_EVAL_F32 == type || TY_EVAL_F64 == type)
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

/* The CustomPath of an aggregate, with the private list the executor reads,
 * as an upper path of grouped. */
static void add_fx_path(RelOptInfo *grouped, bool keyed, List *priv,
                        const CustomPathMethods *methods) {
  auto *path = makeNode(CustomPath);
  path->path.pathtype = T_CustomScan;
  path->path.parent = grouped;
  path->path.pathtarget = grouped->reltarget;
  path->path.rows = keyed ? 200 : 1;
  // Prefer the requested path so the probe can compare implementations.
  path->path.startup_cost = 0;
  path->path.total_cost = 0;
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
 */
static void add_join_path(PlannerInfo *root, RelOptInfo *input,
                          RelOptInfo *grouped) {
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
  auto resolve = [&](Node *e, std::string &name, fx_type_t &type) {
    AttrNumber attnum;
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
    if (!agg_text(e, resolve, clauses))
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
  priv = lappend(priv, sides[0].p.bound);     /* JP_PROBE_BOUND */
  priv = lappend(priv, sides[1].p.bound);     /* JP_BUILD_BOUND */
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
  add_fx_path(grouped, keyed, priv, &join_path_methods);
}

/* Offer the fx path for an aggregate of columns of a column store table,
 * grouped by one of them or not; or of two tables joined. */
void dg_add_fx_path(PlannerInfo *root, RelOptInfo *input, RelOptInfo *grouped) {
  if (RELOPT_JOINREL == input->reloptkind) {
    add_join_path(root, input, grouped);
    return;
  }
  Query *query = root->parse;
  if (!plain_query(root, grouped) || RELOPT_BASEREL != input->reloptkind ||
      !input->sm_columnar ||
      // GROUP BY adds an entry for its output to the range table.
      (query->hasGroupRTE ? 2 : 1) != list_length(query->rtable) ||
      list_length(input->baserestrictinfo) > 1)
    return;
  if (!plain_table(root, input))
    return;

  // The plan's text for fx: a filter, then the aggregates. With a key, fx
  // gives the key and then the aggregates: map says where each column of the
  // scan's target comes from.
  const bool keyed = NIL != query->groupClause;
  plan_text_t p{input->relid};
  auto resolve = [&](Node *e, std::string &name, fx_type_t &type) {
    AttrNumber attnum;
    if (!column_of(e, p.relid, attnum, type))
      return false;
    name = p.use(attnum, type);
    return true;
  };
  std::string clauses;
  if (!filter_text(input, root, p, clauses))
    return;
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
  ListCell *lc;
  foreach (lc, grouped->reltarget->exprs) {
    auto *e = static_cast<Node *>(lfirst(lc));
    if (keyed && !IsA(e, Aggref)) {
      // A column of the target that is not an aggregate is the key.
      AttrNumber attnum;
      fx_type_t type;
      if (!column_of(e, input->relid, attnum, type) || attnum != key->varattno)
        return;
      map = lappend_int(map, 0);
      continue;
    }
    if (!agg_text(e, resolve, clauses))
      return;
    map = lappend_int(map, (keyed ? 1 : 0) + aggs++);
  }
  // With no column named, there is nothing to scan.
  if (p.cols.empty())
    return;
  std::string text = "(plan [";
  List *attnums = NIL;
  for (size_t i = 0; i < p.cols.size(); ++i) {
    text += (0 == i ? "c" : " c") + std::to_string(i) + ":" +
            type_name(p.cols[i].type);
    attnums = lappend_int(attnums, p.cols[i].attnum);
  }
  text += "]" + clauses + "))";

  List *priv = list_make5(makeString(pstrdup(text.c_str())), attnums,
                          makeInteger(input->relid), map, makeInteger(keyed));
  priv = lappend(priv, p.bound);
  add_fx_path(grouped, keyed, priv, &path_methods);
}
