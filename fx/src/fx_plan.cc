/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_plan.cc -- what a plan means: the check of its shape, and the types
 * of its results.
 */
#include <new>
#include <stdio.h>

#include "fx.h"
#include "fx_internal.h"

/* Whether col names a column of the plan: a source's or a calc's. */
static bool column_ok(const std::vector<fx_type_t> &all, int32_t col) {
  return col >= 0 && static_cast<size_t>(col) < all.size();
}

/* The types of every column of a plan: the source's, then each calc's. */
int fx_column_types(const fx_plan_t &plan, std::vector<fx_type_t> &out) {
  std::vector<fx_type_t> all = plan.columns;
  for (const fx_calc_t &calc : plan.calcs) {
    ty_prog_t *prog = nullptr;
    if (0 != ty_prog_compile(calc.program.data(), calc.program.size(), &prog))
      return fx_set_error(FX_ERR_INVALID, ty_errmsg());
    int rc = 0;
    // A calc reads the columns before it: the source's and earlier calcs.
    if (ty_prog_nparams(prog) != calc.cols.size()) {
      rc = fx_set_error(FX_ERR_INVALID,
                        "a calc's parameters and its columns differ");
    }
    for (size_t k = 0; 0 == rc && k < calc.cols.size(); ++k) {
      const ty_eval_slot_t p = ty_prog_param(prog, k);
      if (!column_ok(all, calc.cols[k]))
        rc = fx_set_error(FX_ERR_INVALID, "a calc reads a missing column");
      else if (!p.vec || p.type != all[calc.cols[k]])
        rc = fx_set_error(FX_ERR_INVALID,
                          "a calc's parameter is not a vector of its "
                          "column's type");
    }
    const ty_eval_slot_t res = ty_prog_result(prog);
    if (0 == rc && !res.vec)
      rc = fx_set_error(FX_ERR_INVALID, "a calc is not a vector");
    ty_prog_free(prog);
    if (0 != rc)
      return -1;
    all.push_back(res.type);
  }
  out = std::move(all);
  return 0;
}

/* The type of an aggregate's result, or -1 with fx's error set. */
static int agg_type(const std::vector<fx_type_t> &all, const fx_agg_t &agg,
                    fx_type_t &out) {
  if (FX_AGG_COUNT_STAR == agg.kind) {
    out = TY_EVAL_I64;
    return 0;
  }
  if (!column_ok(all, agg.col))
    return fx_set_error(FX_ERR_INVALID, "an aggregate reads a missing column");
  fx_type_t type = all[agg.col];
  switch (agg.kind) {
  case FX_AGG_COUNT:
    out = TY_EVAL_I64;
    return 0;
  case FX_AGG_SUM:
    // Of a decimal, the sum is a d128 at the column's scale. Of an int8,
    // PostgreSQL's sum is a numeric: not yet. Of a float, it is the float's
    // own addition, in row order: not yet.
    if (TY_EVAL_D64 == type || TY_EVAL_D128 == type) {
      out = TY_EVAL_D128;
      return 0;
    }
    if (TY_EVAL_I16 != type && TY_EVAL_I32 != type)
      return fx_set_error(FX_ERR_UNSUPPORTED,
                          "sum of this type is not supported");
    out = TY_EVAL_I64;
    return 0;
  case FX_AGG_MIN:
  case FX_AGG_MAX:
    if (TY_EVAL_BOOL == type)
      return fx_set_error(FX_ERR_UNSUPPORTED,
                          "min and max of a bool are not supported");
    out = type;
    return 0;
  case FX_AGG_COUNT_STAR:
    break;
  }
  return fx_set_error(FX_ERR_INVALID, "an aggregate of an unknown kind");
}

/* Check a plan's shape. */
int fx_plan_check(const fx_plan_t &plan) {
  if (plan.columns.empty())
    return fx_set_error(FX_ERR_INVALID, "a plan has no column");
  for (fx_type_t type : plan.columns) {
    if (0 == fx_type_width(type))
      return fx_set_error(FX_ERR_INVALID, "a column has an unknown type");
  }
  std::vector<fx_type_t> all;
  if (0 != fx_column_types(plan, all))
    return -1;
  if (plan.filter.empty() != plan.filter_cols.empty())
    return fx_set_error(FX_ERR_INVALID,
                        "a filter and its columns come together");
  for (int32_t col : plan.filter_cols) {
    // The filter runs before the calcs, which run on the rows it passes.
    if (col < 0 || static_cast<size_t>(col) >= plan.columns.size())
      return fx_set_error(FX_ERR_INVALID,
                          "the filter reads a missing column of the source");
  }
  const bool aggregating = !plan.aggs.empty() || !plan.group_cols.empty();
  if (aggregating && !plan.out_cols.empty())
    return fx_set_error(FX_ERR_INVALID,
                        "a plan aggregates or gives columns, not both");
  if (!aggregating && plan.out_cols.empty())
    return fx_set_error(FX_ERR_INVALID, "a plan gives nothing");
  // Keys take memory for their groups, as a join's rows do.
  if (!plan.group_cols.empty() && 0 == plan.memory_limit)
    return fx_set_error(FX_ERR_INVALID, "a plan with keys has no memory");
  for (int32_t col : plan.group_cols) {
    if (!column_ok(all, col))
      return fx_set_error(FX_ERR_INVALID, "a key is a missing column");
    // A float's key needs a rule for NaN and for -0.0 and 0.0: not yet.
    if (TY_EVAL_F32 == all[col] || TY_EVAL_F64 == all[col])
      return fx_set_error(FX_ERR_UNSUPPORTED,
                          "a key of a float is not supported");
    // A decimal's key: the columns' scales may differ, a rule of the caller.
    if (TY_EVAL_D64 == all[col] || TY_EVAL_D128 == all[col])
      return fx_set_error(FX_ERR_UNSUPPORTED,
                          "a key of a decimal is not supported");
  }
  for (int32_t col : plan.out_cols) {
    if (!column_ok(all, col))
      return fx_set_error(FX_ERR_INVALID, "an output is a missing column");
  }
  const fx_spill_t &sp = plan.spill;
  if (nullptr == sp.dir && (nullptr != sp.prefix || nullptr != sp.grow ||
                            nullptr != sp.gone || nullptr != sp.check))
    return fx_set_error(FX_ERR_INVALID, "a spill has hooks and no directory");
  if (nullptr != sp.dir && '\0' == sp.dir[0])
    return fx_set_error(FX_ERR_INVALID, "a spill has an empty directory");
  for (const fx_agg_t &agg : plan.aggs) {
    fx_type_t ignored;
    if (0 != agg_type(all, agg, ignored))
      return -1;
  }
  return 0;
}

/* The type of each column of the results. */
int fx_result_types(const fx_plan_t &plan, std::vector<fx_type_t> &out) {
  try {
    if (0 != fx_plan_check(plan))
      return -1;
    std::vector<fx_type_t> all, types;
    if (0 != fx_column_types(plan, all))
      return -1;
    for (int32_t col : plan.group_cols)
      types.push_back(all[col]);
    for (const fx_agg_t &agg : plan.aggs) {
      fx_type_t type;
      if (0 != agg_type(all, agg, type))
        return -1;
      types.push_back(type);
    }
    for (int32_t col : plan.out_cols)
      types.push_back(all[col]);
    out = std::move(types);
    return 0;
  } catch (const std::bad_alloc &) {
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  } catch (...) {
    return fx_set_error(FX_ERR_INTERNAL, "an exception inside fx");
  }
}
