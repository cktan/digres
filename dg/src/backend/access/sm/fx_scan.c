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
 * temporary files (BufFile) as fx's spill.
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
#include "optimizer/pathnode.h"
#include "optimizer/optimizer.h"
#include "parser/parsetree.h"
#include "storage/buffile.h"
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
   * The files of fx's spill (fx/SPILL_PLAN.md): a PostgreSQL temporary
   * file each, a BufFile, which sm's virtual files (fd.c) carry and which
   * keeps temp_file_limit and cleans up as a transaction aborts. A file's
   * id is its place here. An error of a file is held, as a source's is.
   */
  struct spill_files_t {
    source_error_t *error; /* the execution's, which outlives the files */
    std::vector<BufFile *> files;
  };

  /*
   * What one execution of the scan holds: fx's execution, the source's
   * error and the spill's files. A local owns it, so that it is released
   * as an error unwinds: a failed portal never calls ExecutorEnd.
   */
  struct fx_run_t {
    fx_exec_t *exec = nullptr;
    source_error_t error;
    spill_files_t spill{&error, {}};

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
 * Run f, a call of a spill file. A PostgreSQL error, or any other exception,
 * must not unwind through fx: it is held, and fx is told the spill failed.
 */
template<class F> static int spill_try(void *ctx, F f) {
  auto *sp = static_cast<spill_files_t *>(ctx);
  try {
    pg_try_scope_t scope;
    CHECK_FOR_INTERRUPTS();
    f(*sp);
    return 0;
  }
  catch(const pg_error_t &) { sp->error->pg_error = true; }
  catch(...) { sp->error->other = std::current_exception(); }
  return fx_set_error(FX_ERR_SPILL, "a spill file failed");
}

/* The spill's create: a temporary file, inside the transaction alone. */
static int fx_spill_create(void *ctx, int *file) {
  return spill_try(ctx, [file](spill_files_t &sp) {
    // false: the file goes at the end of the transaction, whatever else.
    BufFile *bf = BufFileCreateTemp(false);
    sp.files.push_back(bf);
    *file = static_cast<int>(sp.files.size()) - 1;
  });
}

/* The spill's write: append len bytes. */
static int fx_spill_write(void *ctx, int file, const void *buf, uint32_t len) {
  return spill_try(ctx, [=](spill_files_t &sp) {
    BufFileWrite(sp.files[file], buf, len);
  });
}

/* The spill's rewind: end the writes, read from the first byte. */
static int fx_spill_rewind(void *ctx, int file) {
  return spill_try(ctx, [=](spill_files_t &sp) {
    if (0 != BufFileSeek(sp.files[file], 0, 0, SEEK_SET))
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                      errmsg("fx: could not rewind a spill file")));
  });
}

/* The spill's read: up to len bytes, 0 at the end. */
static int fx_spill_read(void *ctx, int file, void *buf, uint32_t len,
                         uint32_t *got) {
  return spill_try(ctx, [=](spill_files_t &sp) {
    *got = static_cast<uint32_t>(BufFileRead(sp.files[file], buf, len));
  });
}

/* The spill's drop: close and delete the file. It must not fail: fx calls
 * it as an error unwinds. */
static void fx_spill_drop(void *ctx, int file) {
  auto *sp = static_cast<spill_files_t *>(ctx);
  try {
    pg_try_scope_t scope;
    BufFileClose(sp->files[file]);
  }
  catch(...) {}
  sp->files[file] = nullptr;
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

/* Open fx over an sm scan of the plan's columns, for this statement's
 * snapshot. */
static void open_run(CustomScanState *scan, fx_run_t *run) {
  auto *plan = castNode(CustomScan, scan->ss.ps.plan);
  const char *text = strVal(linitial(plan->custom_private));
  std::vector<AttrNumber> attnums;
  int attnum;
  foreach_int(attnum, static_cast<const List *>(lsecond(plan->custom_private)))
      attnums.push_back(attnum);
  // The qual's column, strategy and constant, to prune row groups by.
  const List *bound = static_cast<List *>(list_nth(plan->custom_private, 5));
  AttrNumber bound_attnum = 0;
  int strategy = 0;
  Datum value = 0;
  if (NIL != bound) {
    Relation rel = scan->ss.ss_currentRelation;
    bound_attnum = intVal(linitial(bound));
    strategy = intVal(lsecond(bound));
    value = bound_datum(
        TupleDescAttr(RelationGetDescr(rel), bound_attnum - 1)->atttypid,
        DatumGetInt64(lthird_node(Const, bound)->constvalue));
  }

  fx_plan_t fx_plan;
  if (0 != fx_plan_compile(text, strlen(text), fx_plan))
    ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                    errmsg("fx plan: %s", fx_errmsg())));
  auto *src = new sm_source_t{
      &run->error,
      {smstore_begin_vec_scan(scan->ss.ss_currentRelation, attnums.data(),
                              static_cast<int>(attnums.size()), bound_attnum,
                              strategy, value),
       smstore_end_vec_scan},
      std::vector<ty_chunk_vec_t>(attnums.size()),
      std::vector<std::shared_ptr<const void>>(attnums.size()),
      {},
      {},
      &reinterpret_cast<fx_state_t *>(scan)->batches};
  // The groups that do not fit memory go to files.
  fx_plan.spill = {fx_spill_create, fx_spill_write, fx_spill_rewind,
                   fx_spill_read,   fx_spill_drop,  &run->spill};
  // fx owns the source from this call, and closes it, on failure too.
  if (0 !=
      fx_open(fx_plan, fx_source_t{fx_sm_next, fx_sm_close, src}, run->exec))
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

/* A column the scan reads: its number, and fx's type of it. */
struct scan_col_t {
  AttrNumber attnum;
  fx_type_t type;
};

/* What the plan's text is made of while the planner reads the query. */
struct plan_text_t {
  Index relid;
  std::vector<scan_col_t> cols; /* the plan's columns, in order */
  List *bound = NIL;            /* see filter_text */

  /* The plan's name for column attnum: it is added to the plan if new. */
  std::string use(AttrNumber attnum, fx_type_t type) {
    for (size_t i = 0; i < cols.size(); ++i) {
      if (cols[i].attnum == attnum)
        return "c" + std::to_string(i);
    }
    cols.push_back({attnum, type});
    return "c" + std::to_string(cols.size() - 1);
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
  const std::string col = p.use(attnum, type);
  const std::string tn = type_name(type);
  text += " (filter (cmp." + std::string(name) + "." + tn + ".v " + col +
          " (splat." + tn + " " + std::to_string(v) + ")))";
  if (0 != strategy)
    p.bound = list_make3(makeInteger(attnum), makeInteger(strategy),
                         makeConst(INT8OID, -1, InvalidOid, sizeof(int64),
                                   Int64GetDatum(v), false, true));
  return true;
}

/* Write one aggregate of the target, or say it is not one fx runs. */
static bool agg_text(Node *expr, plan_text_t &p, std::string &text) {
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
  AttrNumber attnum;
  fx_type_t type;
  if (1 != list_length(agg->args) ||
      !column_of(
          reinterpret_cast<Node *>(linitial_node(TargetEntry, agg->args)->expr),
          p.relid, attnum, type))
    return false;
  text += " (" + std::string(name) + " " + p.use(attnum, type) + ")";
  return true;
}

/*
 * Whether the one GROUP BY item of query is a column of relid whose type
 * can be a key: an integer or a bool, as fx has no key of a float. Then set
 * attnum to it, and name to its name in the plan.
 */
static bool group_key(Query *query, plan_text_t &p, AttrNumber &attnum,
                      std::string &name) {
  if (1 != list_length(query->groupClause))
    return false;
  auto *sgc = linitial_node(SortGroupClause, query->groupClause);
  auto *tle = get_sortgroupclause_tle(sgc, query->targetList);
  fx_type_t type;
  if (!column_of(reinterpret_cast<Node *>(tle->expr), p.relid, attnum, type) ||
      TY_EVAL_F32 == type || TY_EVAL_F64 == type)
    return false;
  name = p.use(attnum, type);
  return true;
}

/* Offer the fx path for an aggregate of columns of a column store table,
 * grouped by one of them or not. */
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

  // The plan's text for fx: a filter, then the aggregates. With a key, fx
  // gives the key and then the aggregates: map says where each column of the
  // scan's target comes from.
  const bool keyed = NIL != query->groupClause;
  plan_text_t p{input->relid};
  std::string clauses;
  if (!filter_text(input, root, p, clauses))
    return;
  AttrNumber key_attnum = 0;
  if (keyed) {
    std::string key;
    if (!group_key(query, p, key_attnum, key))
      return;
    clauses += " (group [" + key + "]";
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
      if (!column_of(e, input->relid, attnum, type) || attnum != key_attnum)
        return;
      map = lappend_int(map, 0);
      continue;
    }
    if (!agg_text(e, p, clauses))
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

  auto *path = makeNode(CustomPath);
  path->path.pathtype = T_CustomScan;
  path->path.parent = grouped;
  path->path.pathtarget = grouped->reltarget;
  path->path.rows = keyed ? 200 : 1;
  // Prefer the requested path so the probe can compare implementations.
  path->path.startup_cost = 0;
  path->path.total_cost = 0;
  path->custom_private =
      list_make5(makeString(pstrdup(text.c_str())), attnums,
                 makeInteger(input->relid), map, makeInteger(keyed));
  path->custom_private = lappend(path->custom_private, p.bound);
  path->methods = &path_methods;
  add_path(grouped, &path->path);
}
