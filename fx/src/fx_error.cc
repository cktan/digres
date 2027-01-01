/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_error.cc -- the thread's error state: a code, a message and, for a ty
 * error, ty's code and the row.
 */
#include <string.h>

#include "fx.h"
#include "fx_internal.h"

namespace {

struct fx_error_state_t {
  fx_errnum_t code = FX_OK;
  ty_errnum_t ty = TY_OK;
  uint32_t row = 0;
  char msg[256] = "no error";
};

thread_local fx_error_state_t t_error;

} // namespace

/* Copy msg into the thread's message, cut to fit, and end it with NUL. */
static void set_msg(const char *msg) {
  size_t len = strlen(msg);
  if (len >= sizeof(t_error.msg))
    len = sizeof(t_error.msg) - 1;
  memcpy(t_error.msg, msg, len);
  t_error.msg[len] = '\0';
}

/* The calling thread's last error code. */
fx_errnum_t fx_errnum(void) { return t_error.code; }

/* The calling thread's last error message. */
const char *fx_errmsg(void) { return t_error.msg; }

/* The ty error behind an FX_ERR_EVAL. */
ty_errnum_t fx_errty(void) { return t_error.ty; }

/* The row of the batch that an FX_ERR_EVAL is of. */
uint32_t fx_eval_row(void) { return t_error.row; }

/* The name of an error code. */
const char *fx_errname(fx_errnum_t code) {
  switch (code) {
  case FX_OK:
    return "FX_OK";
  case FX_ERR_INVALID:
    return "FX_ERR_INVALID";
  case FX_ERR_NOMEM:
    return "FX_ERR_NOMEM";
  case FX_ERR_UNSUPPORTED:
    return "FX_ERR_UNSUPPORTED";
  case FX_ERR_SOURCE:
    return "FX_ERR_SOURCE";
  case FX_ERR_EVAL:
    return "FX_ERR_EVAL";
  case FX_ERR_LIMIT:
    return "FX_ERR_LIMIT";
  case FX_ERR_SPILL:
    return "FX_ERR_SPILL";
  case FX_ERR_INTERNAL:
    return "FX_ERR_INTERNAL";
  case FX_ERR_INTERRUPTED:
    return "FX_ERR_INTERRUPTED";
  }
  return "FX_ERR_UNKNOWN";
}

/* Record an error and return -1. */
int fx_set_error(fx_errnum_t code, const char *msg) {
  t_error.code = code;
  t_error.ty = TY_OK;
  t_error.row = 0;
  set_msg(msg);
  return -1;
}

/* Record the calling thread's ty error as an FX_ERR_EVAL, and return -1. */
int fx_error_from_ty(void) {
  t_error.code = FX_ERR_EVAL;
  t_error.ty = ty_errnum();
  t_error.row = ty_erridx();
  set_msg(ty_errmsg());
  return -1;
}
