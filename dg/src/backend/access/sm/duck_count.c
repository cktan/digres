/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */
#include "postgres.h"

#include <exception>
#include <memory>

#include "access/duck_count.h"
#include "access/smstore.h"
#include "catalog/pg_type_d.h"
#include "duckdb_count.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "optimizer/pathnode.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"

struct count_state_t {
  CustomScanState scan;
  TupleTableSlot *input;
  bool done;
};

struct count_input_t {
  smstore_scan_t *scan;
  TupleTableSlot *slot;
  AttrNumber attnum;
};

/* Create a slot for the projected base attribute. */
static void begin_count(CustomScanState *scan, EState *estate, int) {
  auto *state = reinterpret_cast<count_state_t *>(scan);
  state->input = ExecInitExtraTupleSlot(
      estate, RelationGetDescr(scan->ss.ss_currentRelation), &TTSOpsSmRow);
}

/* Read a chunk from the session's Column Store cursor. */
static size_t read_count_input(void *arg, int32_t *values, uint64_t *valid,
                               size_t capacity) {
  pg_try_scope_t scope;
  CHECK_FOR_INTERRUPTS();
  auto *input = static_cast<count_input_t *>(arg);
  size_t n = 0;
  while (n < capacity && smstore_getnext(input->scan, input->slot)) {
    bool isnull;
    Datum value = slot_getattr(input->slot, input->attnum, &isnull);
    if (isnull) {
      values[n] = 0;
      valid[n / 64] &= ~(uint64_t{1} << (n % 64));
    } else {
      values[n] = DatumGetInt32(value);
    }
    ++n;
  }
  return n;
}

/* Run the fixed DuckDB count against the current statement's snapshot. */
static int64 duck_count(CustomScanState *scan, Index rti, AttrNumber attnum,
                        int32 bound) {
  auto *state = reinterpret_cast<count_state_t *>(scan);
  Plan source_plan{};
  Var *var = makeVar(rti, attnum, INT4OID, -1, InvalidOid, 0);
  source_plan.targetlist = list_make1(
      makeTargetEntry(reinterpret_cast<Expr *>(var), 1, NULL, false));

  // Open the projected cursor at the active sm snapshot.
  smstore_scan_t *cursor = smstore_beginscan_seq(
      scan->ss.ss_currentRelation, &source_plan, rti, scan->ss.ps.state);
  std::unique_ptr<smstore_scan_t, decltype(&smstore_endscan)> owner(
      cursor, smstore_endscan);
  count_input_t input{cursor, state->input, attnum};
  try {
    pg_try_scope_t scope;
    const int64 result = fx_duckdb_count_lt(read_count_input, &input, bound);
    ExecClearTuple(state->input);
    return result;
  }
  catch(const pg_error_t &) { pg_re_throw(); }
  catch(const std::exception &err) {
    ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                    errmsg("DuckDB count failed: %s", err.what())));
  }
}

/* Return the single count result. */
static TupleTableSlot *exec_count(CustomScanState *scan) {
  auto *state = reinterpret_cast<count_state_t *>(scan);
  if (state->done)
    return NULL;
  auto *plan = castNode(CustomScan, scan->ss.ps.plan);
  AttrNumber attnum = intVal(linitial(plan->custom_private));
  int32 bound = intVal(lsecond(plan->custom_private));
  bool direct = intVal(lthird(plan->custom_private));
  int64 count =
      direct ? smstore_count_int4_lt(scan->ss.ss_currentRelation, attnum, bound)
             : duck_count(scan, plan->scan.scanrelid, attnum, bound);
  TupleTableSlot *slot = scan->ss.ss_ScanTupleSlot;
  ExecClearTuple(slot);
  slot->tts_values[0] = Int64GetDatum(count);
  slot->tts_isnull[0] = false;
  ExecStoreVirtualTuple(slot);
  state->done = true;
  if (scan->ss.ps.ps_ProjInfo) {
    scan->ss.ps.ps_ExprContext->ecxt_scantuple = slot;
    return ExecProject(scan->ss.ps.ps_ProjInfo);
  }
  return slot;
}

/* Pinned input was released when the count finished. */
static void end_count(CustomScanState *) {}

/* A rescan repeats the count using the current executor state. */
static void rescan_count(CustomScanState *scan) {
  reinterpret_cast<count_state_t *>(scan)->done = false;
}

static const CustomExecMethods exec_methods{
    .CustomName = "Colstore count",
    .BeginCustomScan = begin_count,
    .ExecCustomScan = exec_count,
    .EndCustomScan = end_count,
    .ReScanCustomScan = rescan_count,
};

/* Allocate the selected count node's executor state. */
static Node *create_count_state(CustomScan *) {
  auto *state = static_cast<count_state_t *>(palloc0(sizeof(count_state_t)));
  NodeSetTag(&state->scan, T_CustomScanState);
  state->scan.methods = &exec_methods;
  return reinterpret_cast<Node *>(state);
}

static const CustomScanMethods duck_methods{"DuckDB colstore count",
                                            create_count_state};
static const CustomScanMethods sm_methods{"sm colstore count",
                                          create_count_state};

/* Plan the aggregate as a custom scan over one base relation. */
static Plan *plan_count(PlannerInfo *, RelOptInfo *, CustomPath *path,
                        List *tlist, List *, List *) {
  auto *plan = makeNode(CustomScan);
  plan->scan.scanrelid = intVal(lfourth(path->custom_private));
  plan->scan.plan.targetlist = tlist;
  plan->custom_scan_tlist = list_copy(tlist);
  plan->custom_private = path->custom_private;
  plan->methods =
      intVal(lthird(path->custom_private)) ? &sm_methods : &duck_methods;
  if (NULL == GetCustomScanMethods(plan->methods->CustomName, true))
    RegisterCustomScanMethods(plan->methods);
  return &plan->scan.plan;
}

static const CustomPathMethods path_methods{"Colstore count", plan_count, NULL};

/* Offer the opt-in path for an ungrouped count with one int4 range qual. */
void dg_add_duck_count_path(PlannerInfo *root, RelOptInfo *input,
                            RelOptInfo *grouped) {
  const char *mode = GetConfigOption("digres.duckdb_count", true, false);
  if (NULL == mode)
    return;
  const bool direct = 0 == strcmp(mode, "sm");
  if (!direct && 0 != strcmp(mode, "on"))
    return;

  Query *query = root->parse;
  if (1 != root->query_level || CMD_SELECT != query->commandType ||
      query->hasRowSecurity || query->hasModifyingCTE || query->hasSubLinks ||
      query->hasTargetSRFs || query->rowMarks || query->groupClause ||
      query->groupingSets || query->havingQual ||
      root->hasPseudoConstantQuals || RELOPT_BASEREL != input->reloptkind ||
      !input->sm_columnar || 1 != list_length(query->rtable) ||
      1 != list_length(input->baserestrictinfo) ||
      1 != list_length(grouped->reltarget->exprs))
    return;

  Node *expr = static_cast<Node *>(linitial(grouped->reltarget->exprs));
  if (!IsA(expr, Aggref))
    return;
  auto *agg = castNode(Aggref, expr);
  if (F_COUNT_ != agg->aggfnoid || !agg->aggstar || agg->aggfilter)
    return;

  auto *rte = planner_rt_fetch(input->relid, root);
  auto *rinfo = linitial_node(RestrictInfo, input->baserestrictinfo);
  if (rte->securityQuals || rte->tablesample || rinfo->security_level ||
      !IsA(rinfo->clause, OpExpr))
    return;
  auto *op = castNode(OpExpr, rinfo->clause);
  if (F_INT4LT != get_opcode(op->opno) || 2 != list_length(op->args) ||
      !IsA(linitial(op->args), Var) || !IsA(lsecond(op->args), Const))
    return;
  auto *var = linitial_node(Var, op->args);
  auto *arg = lsecond_node(Const, op->args);
  if (var->varno != static_cast<int>(input->relid) || 0 != var->varlevelsup ||
      var->varattno <= 0 || INT4OID != var->vartype ||
      INT4OID != arg->consttype || arg->constisnull)
    return;

  auto *path = makeNode(CustomPath);
  path->path.pathtype = T_CustomScan;
  path->path.parent = grouped;
  path->path.pathtarget = grouped->reltarget;
  path->path.rows = 1;
  // Prefer the requested path so the probe can compare implementations.
  path->path.startup_cost = 0;
  path->path.total_cost = 0;
  path->custom_private = list_make4(
      makeInteger(var->varattno), makeInteger(DatumGetInt32(arg->constvalue)),
      makeInteger(direct), makeInteger(input->relid));
  path->methods = &path_methods;
  add_path(grouped, &path->path);
}
