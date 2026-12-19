/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */
#ifndef FX_DUCKDB_COUNT_H
#define FX_DUCKDB_COUNT_H

#include <cstdint>
#include <memory>
#include <vector>

#include "ty_chunk.h"

struct fx_int4_batch_t {
  ty_chunk_vec_t vec{};
  std::shared_ptr<const void> owner;
  std::vector<bool> deleted;
};

/* Give a sealed vector or pack up to max_delta delta rows. */
using fx_read_int4_fn = bool (*)(void *arg, uint32_t max_delta,
                                 fx_int4_batch_t &batch);

/* Count input rows where the integer is below the bound. */
int64_t fx_duckdb_count_lt(fx_read_int4_fn read, void *arg, int32_t bound);

#endif
