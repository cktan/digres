/*-------------------------------------------------------------------------
 *
 * pgstrsignal.c
 *	  Identify a Unix signal number
 *
 * This wraps glibc's sigdescr_np(3), not strsignal(3), which POSIX does not
 * make safe to call in two threads at once.
 *
 * Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/port/pgstrsignal.c
 *
 *-------------------------------------------------------------------------
 */

#include "c.h"

/*
 * pg_strsignal
 *
 * Return a string identifying the given Unix signal number.
 *
 * The result is declared "const char *" because callers should not
 * modify the string.  It is a constant, valid for good.
 *
 * This guarantees to return a non-NULL pointer: "unrecognized signal" for
 * a signal with no name, a real-time one included.  Project style is for
 * callers to print the numeric signal value along with the result of this
 * function, so there's no need to work harder than that.
 */
const char *pg_strsignal(int signum) {
  const char *result = sigdescr_np(signum);

  return NULL != result ? result : "unrecognized signal";
}
