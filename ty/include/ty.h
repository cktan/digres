/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * ty.h -- ty's API: the operations of the SQL types, for sm and
 * for digres to call (DESIGN.md). It is C in style and compiled
 * as C++, as sm.h is. ty depends on nothing else in the
 * repository.
 *
 * Conventions that hold throughout, as in sm.h:
 *
 *   - A function returning int returns 0 on success and -1 on
 *     error; the code and message are then read with ty_errnum()
 *     and ty_errmsg(), the hint with ty_errhint(), and the row
 *     of a vector, with ty_erridx(). The error state is per
 *     thread.
 *   - A call that yields a value hands it back through its last
 *     parameter, set only on success. A call that cannot fail
 *     returns its result.
 *   - A result of variable width is the caller's: ty allocates it
 *     with the thread's alloc function (ty_set_alloc), and never
 *     frees it. ty frees only what it allocated and did not
 *     return.
 *   - No C++ exception crosses this boundary, in either direction.
 *     What ty calls, the alloc and free functions, must not throw
 *     or longjmp.
 */
#ifndef TY_H
#define TY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "ty_error.h"

/* ---- the error state ---- */

/* The calling thread's last error code, TY_OK if none. */
ty_errnum_t ty_errnum(void);

/* The calling thread's last error message; "no error" if none. */
const char *ty_errmsg(void);

/*
 * The hint of the calling thread's last error, which says what to do about
 * it, in PostgreSQL's words: "" if it has none.
 */
const char *ty_errhint(void);

/*
 * The index of the row that the calling thread's last error is of, if an
 * operation on vectors raised it (ty_vec.h); 0 for any other error.
 */
uint32_t ty_erridx(void);

/* The name of code, such as "TY_ERR_NOMEM". */
const char *ty_errname(ty_errnum_t code);

/*
 * Record code with msg as the calling thread's error. It is out of line: an
 * inline operation calls it on the rare failure, and costs no more.
 */
void ty_err_record(ty_errnum_t code, const char *msg);

/*
 * Record TY_ERR_RANGE, TY_ERR_DIVZERO, TY_ERR_UNDERFLOW, or TY_ERR_INVALID
 * with msg, as the thread's error, and return -1. They are inline so that
 * a compiler sees the -1: a caller that writes its result only on success
 * is then not taken to read it unwritten after a failure.
 */
static inline int ty_err_range(void) {
  ty_err_record(TY_ERR_RANGE, "result out of range");
  return -1;
}
static inline int ty_err_divzero(void) {
  ty_err_record(TY_ERR_DIVZERO, "division by zero");
  return -1;
}
static inline int ty_err_underflow(void) {
  ty_err_record(TY_ERR_UNDERFLOW, "result underflows");
  return -1;
}
static inline int ty_err_invalid(const char *msg) {
  ty_err_record(TY_ERR_INVALID, msg);
  return -1;
}

/* A branch that is taken on the rare failure. */
#define TY_UNLIKELY(x) __builtin_expect((x) != 0, 0)

/* ---- memory ---- */

/*
 * The functions ty gets memory with, for a result of variable
 * width: a host's memory context, or an arena. They have malloc's
 * and free's signatures, and the same rules as sq's allocator.
 *
 *   - alloc returns size bytes aligned to at least 8, or NULL when
 *     it cannot. ty reports a NULL as TY_ERR_NOMEM.
 *   - free takes a pointer that alloc returned before; ty never
 *     passes NULL. ty calls it only for a piece it outgrew.
 *   - Neither may throw or longjmp.
 *   - ty calls them only on the thread that set them, so they need
 *     no thread safety of their own.
 *   - A result is the caller's, and ty has no call to free one:
 *     the caller frees it as its alloc function suggests, one
 *     piece with free, or all at once, as a memory context does.
 */
typedef void *(*ty_alloc_fn)(size_t size);
typedef void (*ty_free_fn)(void *ptr);

/*
 * Set the alloc and free functions of the calling thread; other
 * threads are not changed. A thread that sets none has malloc and
 * free. Both NULL restores that default; only one NULL fails with
 * TY_ERR_INVALID and changes nothing.
 *
 * Call it at the start of a thread, before the thread's first
 * call that returns a result. Do not change it while a result of
 * the thread is live: free would not match alloc.
 */
int ty_set_alloc(ty_alloc_fn alloc, ty_free_fn free);

/*
 * The calling thread's functions, for the operations in line in the headers:
 * NULL means malloc and free. Use ty_alloc and ty_free, not these.
 */
#ifdef __cplusplus
#define TY_THREAD_LOCAL thread_local
#else
#define TY_THREAD_LOCAL _Thread_local
#endif
extern TY_THREAD_LOCAL ty_alloc_fn ty_t_alloc;
extern TY_THREAD_LOCAL ty_free_fn ty_t_free;

/* size bytes from the thread's alloc function, or malloc; NULL if it fails. */
static inline void *ty_alloc(size_t size) {
  return ty_t_alloc ? ty_t_alloc(size) : malloc(size);
}

/* Give ptr, which ty_alloc returned, to the thread's free function. */
static inline void ty_free(void *ptr) {
  if (ty_t_free) {
    ty_t_free(ptr);
  } else {
    free(ptr);
  }
}

/* ---- the clock of the transaction ---- */

/*
 * The start time of the calling thread's transaction belongs to the host
 * that owns the transaction: sm. ty only reads it, for the operations whose
 * result depends on it ("now", CURRENT_TIME, the conversion of a time to a
 * time with a zone). The host keeps the time in one int64_t, a timestamptz
 * (microseconds since 2000-01-01 00:00:00 UTC), and gives ty a pointer to
 * it. ty reads through the pointer at each call, so a new transaction needs
 * no call: the host changes the value.
 */

/*
 * Set the calling thread's pointer to the host's clock; other threads are
 * not changed. NULL means no clock. The value must stay valid, and change
 * only on this thread, while the pointer is set. Call it before the
 * thread's first call that reads the clock.
 */
void ty_set_xact_clock(const int64_t *start);

/*
 * The calling thread's pointer to the host's clock, as it was set; NULL for
 * none. A host with more than one clock on a thread reads it to see whose
 * clock ty reads, as sm does with its own sessions.
 */
const int64_t *ty_xact_clock(void);

/*
 * The start time of the calling thread's transaction, in *out. Fails with
 * TY_ERR_INVALID when the thread has no clock, or its clock is not set (a
 * value of INT64_MIN means a transaction has not started).
 */
int ty_xact_start(int64_t *out);

#endif /* TY_H */
