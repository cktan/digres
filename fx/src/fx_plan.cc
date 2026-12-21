/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_plan.cc -- what a plan means: the check of its shape, and the types
 * of its results.
 */
#include <stdio.h>

#include "fx.h"
#include "fx_internal.h"

/* Whether col names a column of the plan. */
static bool column_ok(const fx_plan_t &plan, int32_t col) {
  return col >= 0 && static_cast<size_t>(col) < plan.columns.size();
}

/* The type of an aggregate's result, or -1 with fx's error set. */
static int agg_type(const fx_plan_t &plan, const fx_agg_t &agg,
                    fx_type_t &out) {
  if (FX_AGG_COUNT_STAR == agg.kind) {
    out = TY_EVAL_I64;
    return 0;
  }
  if (!column_ok(plan, agg.col))
    return fx_set_error(FX_ERR_INVALID, "an aggregate reads a missing column");
  fx_type_t type = plan.columns[agg.col];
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
  if (plan.filter.empty() != plan.filter_cols.empty())
    return fx_set_error(FX_ERR_INVALID,
                        "a filter and its columns come together");
  for (int32_t col : plan.filter_cols) {
    if (!column_ok(plan, col))
      return fx_set_error(FX_ERR_INVALID, "the filter reads a missing column");
  }
  const bool aggregating = !plan.aggs.empty() || !plan.group_cols.empty();
  if (aggregating && !plan.out_cols.empty())
    return fx_set_error(FX_ERR_INVALID,
                        "a plan aggregates or gives columns, not both");
  if (!aggregating && plan.out_cols.empty())
    return fx_set_error(FX_ERR_INVALID, "a plan gives nothing");
  for (int32_t col : plan.group_cols) {
    if (!column_ok(plan, col))
      return fx_set_error(FX_ERR_INVALID, "a key is a missing column");
    // A float's key needs a rule for NaN and for -0.0 and 0.0: not yet.
    if (TY_EVAL_F32 == plan.columns[col] || TY_EVAL_F64 == plan.columns[col])
      return fx_set_error(FX_ERR_UNSUPPORTED,
                          "a key of a float is not supported");
    // A decimal's key: the columns' scales may differ, a rule of the caller.
    if (TY_EVAL_D64 == plan.columns[col] || TY_EVAL_D128 == plan.columns[col])
      return fx_set_error(FX_ERR_UNSUPPORTED,
                          "a key of a decimal is not supported");
  }
  for (int32_t col : plan.out_cols) {
    if (!column_ok(plan, col))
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
    if (0 != agg_type(plan, agg, ignored))
      return -1;
  }
  return 0;
}

/* The type of each column of the results. */
int fx_result_types(const fx_plan_t &plan, std::vector<fx_type_t> &out) {
  try {
    if (0 != fx_plan_check(plan))
      return -1;
    std::vector<fx_type_t> types;
    for (int32_t col : plan.group_cols)
      types.push_back(plan.columns[col]);
    for (const fx_agg_t &agg : plan.aggs) {
      fx_type_t type;
      if (0 != agg_type(plan, agg, type))
        return -1;
      types.push_back(type);
    }
    for (int32_t col : plan.out_cols)
      types.push_back(plan.columns[col]);
    out = std::move(types);
    return 0;
  } catch (...) {
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  }
}
