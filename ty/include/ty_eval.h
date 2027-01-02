/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * ty_eval.h -- the evaluation engine (../EVAL_PLAN.md): a program of an
 * expression, in Janet's syntax, compiled into bytecode for a stack machine
 * of ty's scalar and vector operations.
 *
 *   ty_prog_compile(text, len, &prog)
 *       Compile one fn form: its parameters, each a name, a colon and a
 *       type, with .v for a vector, then its body. Returns 0, or -1 with
 *       TY_ERR_INVALID and "line:col: why", or TY_ERR_NOMEM. A program is
 *       read only, and threads may share it.
 *
 *   ty_prog_free(prog)
 *       Free a program; NULL is nothing.
 *
 *   ty_prog_dump(prog, out)
 *       Append the bytecode to out, an instruction a line, for a test.
 *
 *   ty_prog_nparams(prog), ty_prog_param(prog, i), ty_prog_result(prog)
 *       What the text declared: the number of parameters, parameter i's
 *       type and whether it is a vector, and the body's. A caller checks
 *       its columns against them: ty_run reads each input as declared.
 *
 *   ty_run_new(prog, max_n, &run)
 *       A thread's state for running prog on batches of at most max_n
 *       rows: the stack's arrays, made once. 0, or -1 with TY_ERR_NOMEM.
 *
 *   ty_run_size(prog, max_n)
 *       The bytes that ty_run_new(prog, max_n, ...) asks for, for a host
 *       that budgets memory before it makes the run. It makes nothing, and
 *       cannot fail. It does not count what the allocator adds, nor the
 *       lists that ty_run makes of the rows that fail.
 *
 *   ty_run(run, n, args, &result)
 *       Run on n rows. args are the parameters, in their order: a vector's
 *       n values and n flags, or a scalar's one value and one flag; a flags
 *       pointer may be NULL, for no null. Returns 0 with result, the n
 *       values and flags of a vector, or the one of a scalar, valid until
 *       the next run; or -1 with the error of the lowest row that is valid
 *       and failed (ty_errnum, ty_errmsg, ty_erridx), or TY_ERR_INVALID for
 *       an n above max_n. A run is one thread's.
 *
 *   ty_run_free(run)
 *       Free a run; NULL is nothing.
 *
 * The language, its names and its rules are in ../EVAL_PLAN.md §4 and §5.
 */
#ifndef TY_EVAL_H
#define TY_EVAL_H

#include <stddef.h>
#include <stdint.h>

#include <string>

#include "ty.h"

typedef struct ty_prog_t ty_prog_t;
typedef struct ty_run_t ty_run_t;

/*
 * A type of the language, as its C type: int16_t, ..., uint8_t for bool,
 * int64_t for d64 and ty_int128_t for d128. The underlying type is
 * fixed, so a value that names no type, which fx_type_width() refuses, is
 * a value of the enum and not undefined behavior.
 */
typedef enum ty_eval_type_t : unsigned int {
  TY_EVAL_I16,
  TY_EVAL_I32,
  TY_EVAL_I64,
  TY_EVAL_F32,
  TY_EVAL_F64,
  TY_EVAL_BOOL,
  TY_EVAL_D64,  /* a decimal64's value, an int64_t: its scale is the caller's */
  TY_EVAL_D128, /* a decimal128's value, a ty_int128_t, 16-byte aligned */
} ty_eval_type_t;

/* A parameter's or a result's type, and whether it is a vector. */
typedef struct ty_eval_slot_t {
  ty_eval_type_t type;
  bool vec;
} ty_eval_slot_t;

/* An input: a vector's values and flags, or a scalar's. */
typedef struct ty_arg_t {
  const void *values;
  const uint8_t *flags; /* NULL: no row is null */
} ty_arg_t;

/* The result: n values and flags, or a scalar's one. */
typedef struct ty_result_t {
  const void *values;
  const uint8_t *flags;
} ty_result_t;

int ty_prog_compile(const char *text, size_t len, ty_prog_t **out);
void ty_prog_free(ty_prog_t *prog);
void ty_prog_dump(const ty_prog_t *prog, std::string &out);
size_t ty_prog_nparams(const ty_prog_t *prog);
ty_eval_slot_t ty_prog_param(const ty_prog_t *prog, size_t i);
ty_eval_slot_t ty_prog_result(const ty_prog_t *prog);
int ty_run_new(const ty_prog_t *prog, uint32_t max_n, ty_run_t **out);
size_t ty_run_size(const ty_prog_t *prog, uint32_t max_n);
void ty_run_free(ty_run_t *run);
int ty_run(ty_run_t *run, uint32_t n, const ty_arg_t *args,
           ty_result_t *result);

#endif /* TY_EVAL_H */
