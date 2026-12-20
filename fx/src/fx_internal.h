/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_internal.h -- what fx's files share.
 */
#ifndef FX_INTERNAL_H
#define FX_INTERNAL_H

#include "fx.h"

/* What one aggregate holds for one group while rows go by. All zero is
 * the state before any row. */
struct cell_t {
  int64_t count; /* rows counted, or rows with a value */
  int64_t
      i; /* a sum, a min or a max of integers; a float4 min or max, its bits */
  double d; /* a min or a max of floats */
};

/* Record the calling thread's ty error as an FX_ERR_EVAL, and return -1. */
int fx_error_from_ty(void);

/* The bytes of one value of a type: 2, 4, 8, 4, 8 and 1. */
static inline uint32_t fx_type_width(fx_type_t type) {
  switch (type) {
  case TY_EVAL_I16:
    return 2;
  case TY_EVAL_I32:
  case TY_EVAL_F32:
    return 4;
  case TY_EVAL_I64:
  case TY_EVAL_F64:
    return 8;
  case TY_EVAL_BOOL:
    return 1;
  }
  return 0;
}

/* Check plan's shape: its columns, its aggregates and its output; not its
 * filter program. Returns 0 or -1 with fx's error set. */
int fx_plan_check(const fx_plan_t &plan);

#endif /* FX_INTERNAL_H */
