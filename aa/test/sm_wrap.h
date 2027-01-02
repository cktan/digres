/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * sm_wrap.h -- the calls of sm that aa makes, as the tests link them: the
 * Makefile wraps each one's C++ symbol (WRAP_SM), so that a test can make
 * one fail, or see a commit at the moment it is made.
 */
#ifndef AA_TEST_SM_WRAP_H
#define AA_TEST_SM_WRAP_H

#include "sm.h"

#include <functional>
#include <string>

/* What the wrapped calls of one thread do. */
struct sm_wrap_t {
  /* The wrapped calls made, which a test sets to 0 to count from. */
  int calls = 0;
  /* Fail the call that makes calls this number, once; 0 for none. */
  int fail_at = 0;
  /* Fail the next call of this function, once; empty for none. */
  std::string fail_name;
  /* The error a failed call gives. */
  int errnum = SM_ERR_IO;
  /* The function that failed last; empty for none. */
  std::string failed;
  /* Run after each sm_commit() that succeeds, before it returns to aa,
   * which still holds its commit order. */
  std::function<void()> on_commit;
};
extern thread_local sm_wrap_t sm_wrap;

#endif /* AA_TEST_SM_WRAP_H */
