/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_scan.c -- run an aggregate of one int4 column of a column store
 * table on fx (../../../../../fx/FX_DESIGN.md), the columnar executor.
 *
 * The planner offers this path, and prefers it, when the query is
 *
 *   SELECT count(*), count(x), sum(x), min(x), max(x)
 *   FROM t [WHERE x <op> const]
 *
 * or, with the key the same column,
 *
 *   SELECT x, count(*), sum(x), ... FROM t [WHERE x <op> const] GROUP BY x
 *
 * for one int4 column x. It writes the plan's text for fx and keeps it in
 * the CustomScan, with the map of the scan's columns to fx's. The executor
 * opens an sm batch scan of x as fx's source and reads fx to its end. The
 * one row of an ungrouped aggregate is given at once. The rows of groups
 * are put in a tuplestore, which spills to disk past work_mem, and given
 * from it: the fx execution is closed before the first row goes up, so an
 * error cannot leave it open.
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
#include "catalog/pg_type_d.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#include "executor/executor.h"
#include "fx.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "optimizer/pathnode.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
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

  /* The source: sm's batch scan of one int4 column. */
  struct sm_source_t {
    source_error_t *error; /* the execution's, which outlives the source */
    std::unique_ptr<sm_int4_scan_t, decltype(&smstore_end_int4_scan)> scan;
    std::shared_ptr<const void> owner; /* keeps the batch's buffers alive */
    std::vector<bool> deleted;
    std::vector<uint8_t> dead;
    uint64_t *batches; /* the node's count of the batches read */
  };

  /*
   * What one execution of the scan holds: fx's execution and the source's
   * error. A local owns it, so that it is released as an error unwinds: a
   * failed portal never calls ExecutorEnd.
   */
  struct fx_run_t {
    fx_exec_t *exec = nullptr;
    source_error_t error;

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
    ty_chunk_vec_t vec{};
    do {
      CHECK_FOR_INTERRUPTS();
      // The batch before is released as the next is read.
      src->owner.reset();
      if (!smstore_next_int4_batch(src->scan.get(), max_n, vec, src->owner,
                                   src->deleted))
        return 1;
    } while (0 == vec.n);
    ++*src->batches;
    batch.n = vec.n;
    batch.cols[0] = vec;
    batch.dead = nullptr;
    if (!src->deleted.empty()) {
      src->dead.assign(vec.n, 0);
      for (uint32_t i = 0; i < vec.n; ++i)
        src->dead[i] = src->deleted[i];
      batch.dead = src->dead.data();
    }
    return 0;
  }
  catch(const pg_error_t &) { src->error->pg_error = true; }
  catch(...) { src->error->other = std::current_exception(); }
  return fx_set_error(FX_ERR_SOURCE, "reading the column store failed");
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

/* Open fx over an sm scan of the column, for this statement's snapshot. */
static void open_run(CustomScanState *scan, fx_run_t *run) {
  auto *plan = castNode(CustomScan, scan->ss.ps.plan);
  const char *text = strVal(linitial(plan->custom_private));
  const AttrNumber attnum = intVal(lsecond(plan->custom_private));
  // The qual's strategy and constant, to prune row groups by.
  const List *bound = static_cast<List *>(list_nth(plan->custom_private, 5));
  const int strategy = NIL == bound ? 0 : linitial_int(bound);
  const int32 value = NIL == bound ? 0 : lsecond_int(bound);

  fx_plan_t fx_plan;
  if (0 != fx_plan_compile(text, strlen(text), fx_plan))
    ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                    errmsg("fx plan: %s", fx_errmsg())));
  auto *src =
      new sm_source_t{&run->error,
                      {smstore_begin_int4_scan(scan->ss.ss_currentRelation,
                                               attnum, strategy, value),
                       smstore_end_int4_scan},
                      {},
                      {},
                      {},
                      &reinterpret_cast<fx_state_t *>(scan)->batches};
  // fx owns the source from this call, and closes it, on failure too.
  if (0 !=
      fx_open(fx_plan, fx_source_t{fx_sm_next, fx_sm_close, src}, run->exec))
    raise_fx_error(run);
}

/* Nothing opens until the first row is asked for. */
static void begin_fx(CustomScanState *, EState *, int) {}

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
    if (!slot->tts_isnull[k]) {
      if (TY_EVAL_I64 == col.type) {
        int64 v;
        memcpy(&v, static_cast<const uint8_t *>(col.values) + i * sizeof(v),
               sizeof(v));
        slot->tts_values[k] = Int64GetDatum(v);
      } else if (TY_EVAL_I32 == col.type) {
        int32 v;
        memcpy(&v, static_cast<const uint8_t *>(col.values) + i * sizeof(v),
               sizeof(v));
        slot->tts_values[k] = Int32GetDatum(v);
      } else {
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("fx gave a type the scan does not know")));
      }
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
  auto run = std::make_unique<fx_run_t>();
  state->batches = 0;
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

/* Show how many batches the scan read: row groups it prunes are not read. */
static void explain_fx(CustomScanState *scan, List *, ExplainState *es) {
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

/* Allocate the node's executor state. */
static Node *create_fx_state(CustomScan *) {
  auto *state = static_cast<fx_state_t *>(palloc0(sizeof(fx_state_t)));
  NodeSetTag(&state->scan, T_CustomScanState);
  state->scan.methods = &exec_methods;
  return reinterpret_cast<Node *>(state);
}

static const CustomScanMethods scan_methods{"FX colstore aggregate",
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

/* The btree strategy of an int4 comparison that prunes row groups: not
 * "not equal", which prunes none; 0 if none. */
static int compare_strategy(Oid proc) {
  switch (proc) {
  case F_INT4LT:
    return BTLessStrategyNumber;
  case F_INT4LE:
    return BTLessEqualStrategyNumber;
  case F_INT4EQ:
    return BTEqualStrategyNumber;
  case F_INT4GE:
    return BTGreaterEqualStrategyNumber;
  case F_INT4GT:
    return BTGreaterStrategyNumber;
  }
  return 0;
}

/* The name of fx's compare for an int4 comparison, or NULL if none. */
static const char *compare_name(Oid proc) {
  switch (proc) {
  case F_INT4LT:
    return "lt";
  case F_INT4LE:
    return "le";
  case F_INT4EQ:
    return "eq";
  case F_INT4NE:
    return "ne";
  case F_INT4GE:
    return "ge";
  case F_INT4GT:
    return "gt";
  }
  return NULL;
}

/* Whether e is a Var of the relation's int4 column; its number goes to attnum.
 */
static bool int4_column(Node *e, Index relid, AttrNumber &attnum) {
  if (!IsA(e, Var))
    return false;
  auto *var = castNode(Var, e);
  if (var->varno != static_cast<int>(relid) || 0 != var->varlevelsup ||
      var->varattno <= 0 || INT4OID != var->vartype)
    return false;
  if (0 != attnum && attnum != var->varattno)
    return false; // two columns: the source reads one
  attnum = var->varattno;
  return true;
}

/*
 * Write the filter clause for the one qual, or leave text alone if none.
 * The qual's strategy and constant go to bound, for the scan to prune row
 * groups by: list_make2_int(strategy, value), or NIL for none.
 */
static bool filter_text(RelOptInfo *input, PlannerInfo *root,
                        AttrNumber &attnum, std::string &text, List *&bound) {
  if (NIL == input->baserestrictinfo)
    return true;
  auto *rte = planner_rt_fetch(input->relid, root);
  auto *rinfo = linitial_node(RestrictInfo, input->baserestrictinfo);
  if (1 != list_length(input->baserestrictinfo) || rte->securityQuals ||
      rinfo->security_level || !IsA(rinfo->clause, OpExpr))
    return false;
  auto *op = castNode(OpExpr, rinfo->clause);
  const char *name = compare_name(get_opcode(op->opno));
  if (NULL == name || 2 != list_length(op->args) ||
      !int4_column(static_cast<Node *>(linitial(op->args)), input->relid,
                   attnum) ||
      !IsA(lsecond(op->args), Const))
    return false;
  auto *arg = lsecond_node(Const, op->args);
  if (INT4OID != arg->consttype || arg->constisnull)
    return false;
  text += " (filter (cmp." + std::string(name) + ".i32.v x (splat.i32 " +
          std::to_string(DatumGetInt32(arg->constvalue)) + ")))";
  const int strategy = compare_strategy(get_opcode(op->opno));
  if (0 != strategy)
    bound = list_make2_int(strategy, DatumGetInt32(arg->constvalue));
  return true;
}

/* Write one aggregate of the target, or say it is not one fx runs. */
static bool agg_text(Node *expr, Index relid, AttrNumber &attnum,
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
  const char *name = NULL;
  switch (agg->aggfnoid) {
  case F_COUNT_ANY:
    name = "count";
    break;
  case F_SUM_INT4:
    name = "sum";
    break;
  case F_MIN_INT4:
    name = "min";
    break;
  case F_MAX_INT4:
    name = "max";
    break;
  default:
    return false;
  }
  if (1 != list_length(agg->args) ||
      !int4_column(
          reinterpret_cast<Node *>(linitial_node(TargetEntry, agg->args)->expr),
          relid, attnum))
    return false;
  text += " (" + std::string(name) + " x)";
  return true;
}

/*
 * Whether the one GROUP BY item of query is the int4 column of relid, the
 * column the source reads: then set attnum to it.
 */
static bool group_key(Query *query, Index relid, AttrNumber &attnum) {
  if (1 != list_length(query->groupClause))
    return false;
  auto *sgc = linitial_node(SortGroupClause, query->groupClause);
  auto *tle = get_sortgroupclause_tle(sgc, query->targetList);
  return int4_column(reinterpret_cast<Node *>(tle->expr), relid, attnum);
}

/* Offer the opt-in path for an aggregate of one int4 column, grouped by it
 * or not. */
void dg_add_fx_path(PlannerInfo *root, RelOptInfo *input, RelOptInfo *grouped) {
  Query *query = root->parse;
  if (1 != root->query_level || CMD_SELECT != query->commandType ||
      query->hasRowSecurity || query->hasModifyingCTE || query->hasSubLinks ||
      query->hasTargetSRFs || query->rowMarks || query->groupingSets ||
      query->havingQual || query->distinctClause || query->hasWindowFuncs ||
      root->hasPseudoConstantQuals || RELOPT_BASEREL != input->reloptkind ||
      !input->sm_columnar ||
      // GROUP BY adds an entry for its output to the range table.
      (query->hasGroupRTE ? 2 : 1) != list_length(query->rtable) ||
      list_length(input->baserestrictinfo) > 1 ||
      NIL == grouped->reltarget->exprs)
    return;
  auto *rte = planner_rt_fetch(input->relid, root);
  // An inheritance parent counts its children too: the scan reads one table.
  if (rte->inh || rte->securityQuals || rte->tablesample)
    return;

  // The plan's text for fx: a filter of the column, then its aggregates.
  // With a key, fx gives the key and then the aggregates: map says where
  // each column of the scan's target comes from.
  const bool keyed = NIL != query->groupClause;
  AttrNumber attnum = 0;
  std::string text = "(plan [x:i32]";
  List *bound = NIL;
  if (!filter_text(input, root, attnum, text, bound))
    return;
  if (keyed) {
    if (!group_key(query, input->relid, attnum))
      return;
    text += " (group [x]";
  } else {
    text += " (agg";
  }
  List *map = NIL;
  int aggs = 0;
  ListCell *lc;
  foreach (lc, grouped->reltarget->exprs) {
    auto *e = static_cast<Node *>(lfirst(lc));
    if (keyed && !IsA(e, Aggref)) {
      // A column of the target that is not an aggregate is the key.
      if (!int4_column(e, input->relid, attnum))
        return;
      map = lappend_int(map, 0);
      continue;
    }
    if (!agg_text(e, input->relid, attnum, text))
      return;
    map = lappend_int(map, (keyed ? 1 : 0) + aggs++);
  }
  text += "))";
  // With no column named, there is nothing to scan.
  if (0 == attnum)
    return;

  auto *path = makeNode(CustomPath);
  path->path.pathtype = T_CustomScan;
  path->path.parent = grouped;
  path->path.pathtarget = grouped->reltarget;
  path->path.rows = keyed ? 200 : 1;
  // Prefer the requested path so the probe can compare implementations.
  path->path.startup_cost = 0;
  path->path.total_cost = 0;
  path->custom_private =
      list_make5(makeString(pstrdup(text.c_str())), makeInteger(attnum),
                 makeInteger(input->relid), map, makeInteger(keyed));
  path->custom_private = lappend(path->custom_private, bound);
  path->methods = &path_methods;
  add_path(grouped, &path->path);
}
