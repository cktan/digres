/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_internal.h -- what fx's files share.
 */
#ifndef FX_INTERNAL_H
#define FX_INTERNAL_H

#include <stddef.h>
#include <string.h>

#include "fx.h"

/* What one aggregate holds for one group while rows go by. All zero is
 * the state before any row. */
struct cell_t {
  int64_t count; /* rows counted, or rows with a value */
  int64_t
      i; /* a sum, a min or a max of integers; a float4 min or max, its bits */
  double d; /* a min or a max of floats */
};

/* A 128-bit value in a cell: a decimal's sum, min or max. It is kept in i
 * and d, which are adjacent: 16 bytes, so the cell stays 24 bytes. */
static_assert(offsetof(cell_t, d) == offsetof(cell_t, i) + 8,
              "a cell's i and d are adjacent");
static inline ty_int128_t cell_wide(const cell_t &c) {
  ty_int128_t v;
  memcpy(&v, reinterpret_cast<const uint8_t *>(&c) + offsetof(cell_t, i), 16);
  return v;
}
static inline void set_cell_wide(cell_t &c, ty_int128_t v) {
  memcpy(reinterpret_cast<uint8_t *>(&c) + offsetof(cell_t, i), &v, 16);
}

/*
 * Add the rows of one batch, where m[i] is 0, to the cell c of a sum of T, an
 * int16_t or an int32_t. The sum is an error if it passes an int8 after any
 * row, as in PostgreSQL. Returns 0, or -1 with the error set.
 */
template <class T>
int fx_sum_ints(cell_t &c, uint32_t n, const T *v, const uint8_t *m);

/* The types of every column of a plan: the source's, then the calcs'. Returns
 * 0, or -1 with the error set for a calc that does not compile or does not
 * fit its columns. */
int fx_column_types(const fx_plan_t &plan, std::vector<fx_type_t> &out);

/* Record the calling thread's ty error as an FX_ERR_EVAL, and return -1. */
int fx_error_from_ty(void);

/* Call the host's check, if it has one. Returns 0, or -1 with the error set. */
static inline int fx_check_cancel(const fx_cancel_t &cancel) {
  if (nullptr != cancel.check && 0 != cancel.check(cancel.ctx))
    return fx_set_error(FX_ERR_INTERRUPTED, "the host stopped the plan");
  return 0;
}

/* The bytes of one value of a type: 2, 4, 8, 4, 8, 1, 8 and 16. */
static inline uint32_t fx_type_width(fx_type_t type) {
  switch (type) {
  case TY_EVAL_I16:
    return 2;
  case TY_EVAL_I32:
  case TY_EVAL_F32:
    return 4;
  case TY_EVAL_I64:
  case TY_EVAL_F64:
  case TY_EVAL_D64:
    return 8;
  case TY_EVAL_D128:
    return 16;
  case TY_EVAL_BOOL:
    return 1;
  }
  return 0;
}

/* What the execution or the join under a source keeps for it: the batch of
 * results given last, and where its counts go as it closes, or nullptr. */
struct fx_as_source_t {
  fx_result_t result;
  fx_stats_t *stats = nullptr;
};

/* Show r, one batch of results, as batch, of at most max_n rows: its columns
 * are r's own arrays. Returns 0, or -1 with the error set. */
int fx_batch_of_result(const fx_result_t &r, uint32_t max_n, fx_batch_t &batch);

/* Check plan's shape: its columns, its aggregates and its output; not its
 * filter program. Returns 0 or -1 with fx's error set. */
int fx_plan_check(const fx_plan_t &plan);

#endif /* FX_INTERNAL_H */
