/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * run_child.h -- a test case in a process of its own, for what a process does
 * once.
 */
#ifndef TY_TEST_RUN_CHILD_H
#define TY_TEST_RUN_CHILD_H

#include <stdlib.h>
#include <unistd.h>

#include <string>

#include "doctest.h"

/* Run the skipped test case that name matches in a new process of this
   program, with env set before it: its exit status. */
inline int run_child(const std::string &env, const std::string &name) {
  char self[4096];
  ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);

  REQUIRE(0 < n);
  self[n] = '\0';
  return system((env + " '" + self + "' --no-skip --test-case='" + name +
                 "' > /dev/null 2>&1")
                    .c_str());
}

#endif /* TY_TEST_RUN_CHILD_H */
