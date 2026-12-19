/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_scan.c -- run an ungrouped aggregate of one int4 column of a column
 * store table on fx (../../../../../fx/FX_DESIGN.md), the columnar executor.
 *
 * The planner offers this path when digres.fx is on and the query is
 *
 *   SELECT count(*), count(x), sum(x), min(x), max(x)
 *   FROM t [WHERE x <op> const]
 *
 * for one int4 column x. It writes the plan's text for fx and keeps it in
 * the CustomScan. The executor opens an sm batch scan of x as fx's source,
 * and gives the one row fx returns.
 */
#include "postgres.h"

#include <exception>
#include <memory>
#include <string>
#include <vector>

#include "access/fx_scan.h"
#include "access/smstore.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_type_d.h"
#include "executor/executor.h"
#include "fx.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "optimizer/pathnode.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"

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

  fx_plan_t fx_plan;
  if (0 != fx_plan_compile(text, strlen(text), fx_plan))
    ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                    errmsg("fx plan: %s", fx_errmsg())));
  auto *src = new sm_source_t{
      &run->error,
      {smstore_begin_int4_scan(scan->ss.ss_currentRelation, attnum),
       smstore_end_int4_scan},
      {},
      {},
      {}};
  // fx owns the source from this call, and closes it, on failure too.
  if (0 !=
      fx_open(fx_plan, fx_source_t{fx_sm_next, fx_sm_close, src}, run->exec))
    raise_fx_error(run);
}

/* Nothing opens until the first row is asked for. */
static void begin_fx(CustomScanState *, EState *, int) {}

/* Return the one row of results. */
static TupleTableSlot *exec_fx(CustomScanState *scan) {
  auto *state = reinterpret_cast<fx_state_t *>(scan);
  if (state->done)
    return NULL;
  state->done = true;
  // The whole execution is in this call: open, read the row, close. The
  // owner releases it if an error leaves.
  auto run = std::make_unique<fx_run_t>();
  open_run(scan, run.get());

  fx_result_t result;
  if (0 != fx_next(run->exec, result))
    raise_fx_error(run.get());
  TupleTableSlot *slot = scan->ss.ss_ScanTupleSlot;
  ExecClearTuple(slot);
  for (size_t k = 0; k < result.cols.size(); ++k) {
    const fx_out_col_t &col = result.cols[k];
    slot->tts_isnull[k] = 0 != (col.flags[0] & TY_VEC_NULL);
    slot->tts_values[k] = 0;
    if (slot->tts_isnull[k])
      continue;
    if (TY_EVAL_I64 == col.type)
      slot->tts_values[k] =
          Int64GetDatum(*static_cast<const int64 *>(col.values));
    else if (TY_EVAL_I32 == col.type)
      slot->tts_values[k] =
          Int32GetDatum(*static_cast<const int32 *>(col.values));
    else
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                      errmsg("fx gave a type the scan does not know")));
  }
  ExecStoreVirtualTuple(slot);
  // The sm scan is released here, before the row goes up.
  fx_close(run->exec);
  run->exec = nullptr;
  if (scan->ss.ps.ps_ProjInfo) {
    scan->ss.ps.ps_ExprContext->ecxt_scantuple = slot;
    return ExecProject(scan->ss.ps.ps_ProjInfo);
  }
  return slot;
}

/* Nothing is held between calls: the run lived in exec_fx. */
static void end_fx(CustomScanState *) {}

/* A rescan runs the aggregate again. */
static void rescan_fx(CustomScanState *scan) {
  reinterpret_cast<fx_state_t *>(scan)->done = false;
}

static const CustomExecMethods exec_methods{
    .CustomName = "FX colstore aggregate",
    .BeginCustomScan = begin_fx,
    .ExecCustomScan = exec_fx,
    .EndCustomScan = end_fx,
    .ReScanCustomScan = rescan_fx,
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

/* Write the filter clause for the one qual, or leave text alone if none. */
static bool filter_text(RelOptInfo *input, PlannerInfo *root,
                        AttrNumber &attnum, std::string &text) {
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

/* Offer the opt-in path for an ungrouped aggregate of one int4 column. */
void dg_add_fx_path(PlannerInfo *root, RelOptInfo *input, RelOptInfo *grouped) {
  const char *mode = GetConfigOption("digres.fx", true, false);
  if (NULL == mode || 0 != strcmp(mode, "on"))
    return;

  Query *query = root->parse;
  if (1 != root->query_level || CMD_SELECT != query->commandType ||
      query->hasRowSecurity || query->hasModifyingCTE || query->hasSubLinks ||
      query->hasTargetSRFs || query->rowMarks || query->groupClause ||
      query->groupingSets || query->havingQual ||
      root->hasPseudoConstantQuals || RELOPT_BASEREL != input->reloptkind ||
      !input->sm_columnar || 1 != list_length(query->rtable) ||
      list_length(input->baserestrictinfo) > 1 ||
      NIL == grouped->reltarget->exprs)
    return;
  auto *rte = planner_rt_fetch(input->relid, root);
  // An inheritance parent counts its children too: the scan reads one table.
  if (rte->inh || rte->securityQuals || rte->tablesample)
    return;

  // The plan's text for fx: a filter of the column, then its aggregates.
  AttrNumber attnum = 0;
  std::string text = "(plan [x:i32]";
  if (!filter_text(input, root, attnum, text))
    return;
  text += " (agg";
  ListCell *lc;
  foreach (lc, grouped->reltarget->exprs) {
    if (!agg_text(static_cast<Node *>(lfirst(lc)), input->relid, attnum, text))
      return;
  }
  text += "))";
  // With no column named, there is nothing to scan.
  if (0 == attnum)
    return;

  auto *path = makeNode(CustomPath);
  path->path.pathtype = T_CustomScan;
  path->path.parent = grouped;
  path->path.pathtarget = grouped->reltarget;
  path->path.rows = 1;
  // Prefer the requested path so the probe can compare implementations.
  path->path.startup_cost = 0;
  path->path.total_cost = 0;
  path->custom_private =
      list_make3(makeString(pstrdup(text.c_str())), makeInteger(attnum),
                 makeInteger(input->relid));
  path->methods = &path_methods;
  add_path(grouped, &path->path);
}
