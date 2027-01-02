/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * ty_cold.h -- the out-of-line halves of ty's in-line operations. An
 * operation that is in line in a header does its usual case there, and calls
 * one of these for a rare case or an error. They are here only because the
 * in-line bodies, compiled in the host, need them: a host does not include
 * this header, and calls the operation, not its half.
 *
 * A name ends in _slow, _scaled or _full if the function gives the whole
 * operation, for any operands, and has error or err if it only records the
 * error, with PostgreSQL's message, and returns -1.
 */
#ifndef TY_COLD_H
#define TY_COLD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The types of the headers that include this one. */
typedef struct ty_dec64_t ty_dec64_t;
typedef struct ty_dec128_t ty_dec128_t;
typedef struct ty_format_t ty_format_t;
typedef struct ty_interval_t ty_interval_t;
typedef struct ty_string_agg_t ty_string_agg_t;

/* ---- ty_float.h: an argument or a result outside the usual ---- */

int ty_fp64_sqrt_slow(double a, double *r);
int ty_fp64_cbrt_slow(double a, double *r);
int ty_fp64_exp_slow(double a, double *r);
int ty_fp64_ln_slow(double a, double *r);
int ty_fp64_log10_slow(double a, double *r);
int ty_fp64_pow_slow(double a, double b, double *r);
int ty_fp64_acos_slow(double a, double *r);
int ty_fp64_asin_slow(double a, double *r);
int ty_fp64_atan_slow(double a, double *r);
/* which is 0 for cos, 1 for sin and 2 for tan. */
int ty_fp64_sincos_slow(int which, double a, double *r);

/* ---- ty_decimal.h: two operands of any scales ---- */

int ty_dec64_add_scaled(const ty_dec64_t *a, const ty_dec64_t *b,
                        ty_dec64_t *result);
int ty_dec64_sub_scaled(const ty_dec64_t *a, const ty_dec64_t *b,
                        ty_dec64_t *result);
int ty_dec128_add_scaled(const ty_dec128_t *a, const ty_dec128_t *b,
                         ty_dec128_t *result);
int ty_dec128_sub_scaled(const ty_dec128_t *a, const ty_dec128_t *b,
                         ty_dec128_t *result);

/* ---- ty_varlena.h, ty_bytea.h and ty_text.h ---- */

/* The error of ty_vl_new: TY_ERR_RANGE ("requested length too large") if the
 * value may not be so long, TY_ERR_NOMEM ("out of memory") otherwise. */
int ty_vl_new_error(size_t len);

/* A negative SUBSTRING length, TY_ERR_INVALID; and an index outside the
 * bytes, TY_ERR_RANGE. */
int ty_bytea_err_substr_length(void);
int ty_bytea_err_index(long long index, long long limit);

/* A format, or an aggregate, that has to grow or to start. */
int ty_format_put_full(ty_format_t *f, const char *s, size_t len, bool minus,
                       int32_t width);
int ty_string_agg_add_full(ty_string_agg_t *st, const char *d, size_t dlen,
                           const char *v, size_t vlen);

/* ---- ty_datetime.h: the errors ---- */

int ty_date_range_error(void);
int ty_date_infinite_error(void);
int ty_date_to_ts_error(void);
/* time + an infinite interval, or - one if sub. */
int ty_time_interval_error(bool sub);
int ty_interval_to_time_error(void);
/* Each finds which error it is from the operands. */
int ty_timestamp_bin_error(const ty_interval_t *stride, int64_t ts,
                           int64_t origin);
int ty_timestamptz_from_epoch_error(double seconds);
int ty_timestamp_typmod_error(int32_t typmod);

#endif /* TY_COLD_H */
