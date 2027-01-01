/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * error.cc -- the per-thread error state behind ty_errnum(),
 * ty_errmsg(), ty_errhint(), ty_erridx() and ty_errname().
 *
 * The message and the hint are copied into thread-local buffers:
 * nothing is allocated, so an error can be recorded when memory has
 * run out.
 */

#include "error.h"

#include <string.h>

namespace {

constexpr size_t errmsg_size = 256;
constexpr size_t errhint_size = 128;

thread_local ty_errnum_t t_errnum = TY_OK;
thread_local char t_errmsg[errmsg_size] = "no error";
thread_local char t_errhint[errhint_size] = "";
thread_local uint32_t t_erridx = 0;

/* Copy a text into a buffer of size bytes, cut to fit. */
void copy_cut(char *buf, size_t size, const char *text) {
  size_t n = strlen(text);

  if (n > size - 1) {
    n = size - 1;
  }
  memcpy(buf, text, n);
  buf[n] = '\0';
}

} // namespace

/* The calling thread's last error code. */
ty_errnum_t ty_errnum(void) { return t_errnum; }

/* The calling thread's last error message. */
const char *ty_errmsg(void) { return t_errmsg; }

/* The hint of the calling thread's last error, or "". */
const char *ty_errhint(void) { return t_errhint; }

/* The row of the calling thread's last error. */
uint32_t ty_erridx(void) { return t_erridx; }

/* The name of code, or "TY_ERR_UNKNOWN" for one not in the list. */
const char *ty_errname(ty_errnum_t code) {
  switch (code) {
  case TY_OK:
    return "TY_OK";
  case TY_ERR_INVALID:
    return "TY_ERR_INVALID";
  case TY_ERR_NOMEM:
    return "TY_ERR_NOMEM";
  case TY_ERR_EXCEPTION:
    return "TY_ERR_EXCEPTION";
  case TY_ERR_RANGE:
    return "TY_ERR_RANGE";
  case TY_ERR_DIVZERO:
    return "TY_ERR_DIVZERO";
  case TY_ERR_UNDERFLOW:
    return "TY_ERR_UNDERFLOW";
  case TY_ERR_CORRUPT:
    return "TY_ERR_CORRUPT";
  case TY_ERR_LIMIT:
    return "TY_ERR_LIMIT";
  }
  return "TY_ERR_UNKNOWN";
}

/*
 * Record code and msg, cut to fit, and row idx, as the thread's error, with
 * no hint.
 */
int ty_internal::set_error(ty_errnum_t code, const char *msg, uint32_t idx) {
  t_errnum = code;
  t_erridx = idx;
  copy_cut(t_errmsg, errmsg_size, msg);
  t_errhint[0] = '\0';
  return -1;
}

/* Record code, msg and hint, both cut to fit, as the thread's error. */
int ty_internal::set_error_hint(ty_errnum_t code, const char *msg,
                                const char *hint) {
  set_error(code, msg);
  copy_cut(t_errhint, errhint_size, hint);
  return -1;
}

/* Record the error that an inline operation found (ty.h). */
void ty_err_record(ty_errnum_t code, const char *msg) {
  ty_internal::set_error(code, msg);
}
