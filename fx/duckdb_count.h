/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */
#ifndef FX_DUCKDB_COUNT_H
#define FX_DUCKDB_COUNT_H

#include <cstddef>
#include <cstdint>

/* Fill up to capacity integer values and their validity bits. */
using fx_read_int4_fn = size_t (*)(void *arg, int32_t *values, uint64_t *valid,
                                   size_t capacity);

/* Count input rows where the integer is below the bound. */
int64_t fx_duckdb_count_lt(fx_read_int4_fn read, void *arg, int32_t bound);

#endif
