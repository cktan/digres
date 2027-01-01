/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * ty_error.h -- ty's error codes, in C.
 *
 * A code says what kind of thing went wrong, and there are few.
 * A type adds its own kinds (bad text, and so on) when
 * its operations move into ty; each is appended below.
 *
 * Values are explicit and stable: new codes are appended, and
 * existing values never change.
 */
#ifndef TY_ERROR_H
#define TY_ERROR_H

typedef enum ty_errnum_t {
  TY_OK = 0,

  TY_ERR_INVALID = 1, /* a bad argument */
  TY_ERR_NOMEM = 2,   /* the alloc function returned NULL */

  /*
   * An exception reached a call's catch-all, which means a bug. Also
   * the system gave no random bytes, for a uuid.
   */
  TY_ERR_EXCEPTION = 3,

  TY_ERR_RANGE = 4,     /* a result does not fit its type */
  TY_ERR_DIVZERO = 5,   /* a division by zero */
  TY_ERR_UNDERFLOW = 6, /* a result too small for a double: not zero */

  TY_ERR_CORRUPT = 7, /* stored bytes that are not what they say */

  TY_ERR_LIMIT = 8, /* the process has as many of a thing as it may */

  /* The highest code; move it when one is appended. */
  TY_ERR_LAST = TY_ERR_LIMIT
} ty_errnum_t;

#endif /* TY_ERROR_H */
