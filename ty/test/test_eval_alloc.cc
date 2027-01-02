/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_eval_alloc.cc -- the evaluation engine when memory runs out: each
 * allocation of ty_prog_compile and ty_run_new fails in turn, and nothing
 * is left allocated; and ty_run_size gives the bytes of a run. The test
 * binary's operator new counts what is live and the bytes asked for, and
 * fails the allocation a test asks it to; it does nothing else.
 */
#include "doctest.h"
#include "ty_eval.h"

#include <stdlib.h>

#include <atomic>
#include <new>
#include <string>

namespace {

/* Allocations live, and the one to fail, counted down; -1 fails none. */
std::atomic<long> live{0};
std::atomic<long> fail_in{-1};
/* The bytes asked for, of all allocations so far. */
std::atomic<size_t> asked{0};

/*
 * An allocation of n bytes, or nullptr if it is the one to fail: fail_in
 * counts the allocations down to it, and stops at -1.
 */
void *counted_new(size_t n) {
  long left = fail_in.load();
  while (left >= 0 && !fail_in.compare_exchange_weak(left, left - 1)) {
  }
  if (0 == left) {
    return nullptr;
  }
  asked += n;
  void *p = malloc(n ? n : 1);
  if (nullptr != p) {
    live++;
  }
  return p;
}

/* Free an allocation of counted_new. */
void counted_delete(void *p) {
  if (nullptr != p) {
    live--;
    free(p);
  }
}

} // namespace

void *operator new(size_t n) {
  void *p = counted_new(n);
  if (nullptr == p) {
    throw std::bad_alloc();
  }
  return p;
}
void *operator new[](size_t n) { return operator new(n); }
void *operator new(size_t n, const std::nothrow_t &) noexcept {
  return counted_new(n);
}
void *operator new[](size_t n, const std::nothrow_t &) noexcept {
  return counted_new(n);
}
void operator delete(void *p) noexcept { counted_delete(p); }
void operator delete[](void *p) noexcept { counted_delete(p); }
void operator delete(void *p, size_t) noexcept { counted_delete(p); }
void operator delete[](void *p, size_t) noexcept { counted_delete(p); }

// Verify that the engine frees what it made when an allocation fails, and
// says TY_ERR_NOMEM.
// 1. For k from 0, fail the k-th allocation of ty_prog_compile, then of
//    ty_run_new, until one succeeds.
// 2. Each that fails: -1, TY_ERR_NOMEM, a NULL out, and as many
//    allocations live as before the call.
// 3. Both succeed after some, and are freed whole.
TEST_CASE("the engine frees what it made when memory runs out") {
  const std::string text =
      "(fn [x:i32.v k:i32] (let [y (add.i32.vv x (splat.i32 k))]\n"
      "  (cmp.gt.i32.vv y (splat.i32 (mul.i32 k 2)))))";
  // 1. and 2. The compile.
  ty_prog_t *p = nullptr;
  long k = 0;
  for (;; k++) {
    const long before = live.load();
    fail_in = k;
    const int rc = ty_prog_compile(text.data(), text.size(), &p);
    fail_in = -1;
    // Read before doctest's CAPTURE, which may allocate.
    const long after = live.load();
    if (0 == rc) {
      break;
    }
    CAPTURE(k);
    REQUIRE(nullptr == p);
    CHECK(TY_ERR_NOMEM == ty_errnum());
    CHECK(before == after);
  }
  CHECK(k > 5);
  // The run.
  ty_run_t *r = nullptr;
  long j = 0;
  for (;; j++) {
    const long before = live.load();
    fail_in = j;
    const int rc = ty_run_new(p, 2048, &r);
    fail_in = -1;
    // Read before doctest's CAPTURE, which may allocate.
    const long after = live.load();
    if (0 == rc) {
      break;
    }
    CAPTURE(j);
    REQUIRE(nullptr == r);
    CHECK(TY_ERR_NOMEM == ty_errnum());
    CHECK(before == after);
  }
  CHECK(j > 5);
  // 3. Freed whole.
  const long before = live.load();
  ty_run_free(r);
  ty_prog_free(p);
  CHECK(live.load() < before);
}

// Verify that ty_run_size gives the bytes that ty_run_new asks for, so that a
// host can budget a run before it is made.
// 1. Compile programs that differ in what a run holds: a shallow stack, a
//    deep one, locals, constants kept as vectors, and values of 16 bytes.
// 2. For each, and for batches of 0 rows to 10,000, make a run, and compare
//    the bytes it asked operator new for with the size given before.
// 3. Run a batch in which no row fails: it asks for no more.
TEST_CASE("the size of a run is known before it is made") {
  // 1. A sum of sums that all wait on the stack: 30 deep.
  std::string deep = "x";
  for (int i = 0; i < 30; i++) {
    deep = "(add.i32.vv x " + deep + ")";
  }
  const std::string texts[] = {
      "(fn [x:i32.v] (add.i32.vv x x))",
      "(fn [x:i32.v] " + deep + ")",
      "(fn [x:i32.v] (let [y (add.i32.vv x x) z (add.i32.vv y x)]\n"
      "  (mul.i32.vv y z)))",
      "(fn [x:i32.v] (add.i32.vv (add.i32.vv x (splat.i32 3)) (splat.i32 4)))",
      "(fn [x:d128.v] (add.d128.vv x x))",
  };
  size_t last = 0;
  for (const std::string &text : texts) {
    CAPTURE(text);
    ty_prog_t *p = nullptr;
    REQUIRE_MESSAGE(0 == ty_prog_compile(text.data(), text.size(), &p),
                    ty_errmsg());
    // 2.
    for (uint32_t max_n : {0u, 1u, 100u, 2048u, 10000u}) {
      const size_t size = ty_run_size(p, max_n);
      ty_run_t *r = nullptr;
      const size_t before = asked.load();
      const int rc = ty_run_new(p, max_n, &r);
      // Read before doctest's macros, which may allocate.
      const size_t took = asked.load() - before;
      CAPTURE(max_n);
      REQUIRE(0 == rc);
      CHECK(size == took);
      // 3. Zeros fit every type, and no operation fails on them.
      alignas(16) static const unsigned char zeros[10000 * 16] = {};
      const ty_arg_t arg = {zeros, nullptr};
      ty_result_t out;
      const size_t made = asked.load();
      const int ran = ty_run(r, max_n, &arg, &out);
      const size_t more = asked.load() - made;
      CHECK(0 == ran);
      CHECK(0 == more);
      ty_run_free(r);
      last = size;
    }
    // A batch of 10,000 rows needs no less than one place of the stack.
    CHECK(last > 10000 * sizeof(int32_t));
    ty_prog_free(p);
  }
}
