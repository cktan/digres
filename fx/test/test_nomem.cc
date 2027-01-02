/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_nomem.cc -- an allocation that fails, at each point of a join and of
 * an aggregation that spill (fx.h: FX_ERR_NOMEM), and the memory that the
 * join of a hot key takes.
 */
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <new>
#include <string>
#include <vector>

#include "doctest.h"
#include "fake_spill.h"
#include "fx.h"
#include "mem_source.h"

namespace {

/*
 * Allocations until the next one fails, -1 for none, and the blocks this
 * thread has: the test program's operator new and delete count them.
 */
thread_local long fail_in = -1;
thread_local long blocks = 0;
/* The bytes of those blocks, and the most they have been. */
thread_local long bytes = 0;
thread_local long peak = 0;
/* The allocations made, freed since or not. */
thread_local long takes = 0;

/* Count an allocation of n bytes, and make it, or fail if it is its turn. */
void *take(std::size_t n) {
  if (0 == fail_in) {
    fail_in = -1;
    throw std::bad_alloc();
  }
  if (fail_in > 0)
    --fail_in;
  void *p = malloc(0 == n ? 1 : n);
  if (nullptr == p)
    throw std::bad_alloc();
  ++blocks;
  ++takes;
  bytes += static_cast<long>(malloc_usable_size(p));
  peak = std::max(peak, bytes);
  return p;
}

/* Count a block that goes, and free it. */
void give_back(void *p) {
  if (nullptr != p) {
    --blocks;
    bytes -= static_cast<long>(malloc_usable_size(p));
  }
  free(p);
}

} // namespace

/* The program's operator new and delete: as the default, but they count. */
void *operator new(std::size_t n) { return take(n); }
void *operator new[](std::size_t n) { return take(n); }
void operator delete(void *p) noexcept { give_back(p); }
void operator delete[](void *p) noexcept { give_back(p); }
void operator delete(void *p, std::size_t) noexcept { give_back(p); }
void operator delete[](void *p, std::size_t) noexcept { give_back(p); }

namespace {

/* A source of n rows of (key, i), of keys 0 to keys - 1, 50 a batch. */
mem_source_t rows_of(int n, int keys) {
  mem_source_t s;
  for (int from = 0; from < n; from += 50) {
    std::vector<int64_t> k, v;
    for (int i = from; i < n && i < from + 50; ++i) {
      k.push_back(i * 7919 % keys);
      v.push_back(i);
    }
    mem_batch_t b;
    b.n = static_cast<uint32_t>(k.size());
    b.cols = {col_of(k), col_of(v)};
    s.batches.push_back(b);
  }
  return s;
}

/* What a run gave: the rows it made, or -1, and whether an allocation of it
 * failed. */
struct outcome_t {
  long rows = 0;
  bool hit = false;
};

/* Read every batch of x with next, and count the rows: -1 on failure. */
template <class X> long count_rows(X *x, int (*next)(X *, fx_result_t &)) {
  fx_result_t r;
  long rows = 0;
  int rc;
  while (0 == (rc = next(x, r)))
    rows += r.n;
  return rc < 0 ? -1 : rows;
}

/* Run a full join that spills, with the n-th allocation of fx failing. */
outcome_t run_join(const fx_spill_t &spill, long n) {
  fx_join_plan_t plan;
  plan.kind = FX_JOIN_FULL;
  plan.probe_columns = plan.build_columns = {TY_EVAL_I64, TY_EVAL_I64};
  plan.probe_keys = plan.build_keys = {0};
  plan.memory_limit = 3000;
  plan.spill = spill;
  mem_source_t build = rows_of(200, 200), probe = rows_of(250, 250);
  outcome_t o;
  fx_join_t *j = nullptr;
  fail_in = n;
  o.rows = 0 != fx_join_open(plan, mem_src(build), mem_src(probe), j)
               ? -1
               : count_rows(j, fx_join_next);
  fx_join_close(j);
  o.hit = fail_in < 0;
  fail_in = -1;
  CHECK(1 == build.closed);
  CHECK(1 == probe.closed);
  return o;
}

/* Run a group by that spills, with the n-th allocation of fx failing. */
outcome_t run_groups(const fx_spill_t &spill, long n) {
  fx_plan_t plan;
  plan.columns = {TY_EVAL_I64, TY_EVAL_I64};
  plan.group_cols = {0};
  plan.aggs = {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_MAX, 1}};
  plan.memory_limit = 3000;
  plan.spill = spill;
  mem_source_t src = rows_of(400, 200);
  outcome_t o;
  fx_exec_t *x = nullptr;
  fail_in = n;
  o.rows = 0 != fx_open(plan, mem_src(src), x) ? -1 : count_rows(x, fx_next);
  fx_close(x);
  o.hit = fail_in < 0;
  fail_in = -1;
  CHECK(1 == src.closed);
  return o;
}

/*
 * Run a group by over a join of two executions, each the source of the next,
 * with the n-th allocation of fx failing. Each stage that opened closes what
 * is under it.
 */
outcome_t run_chain(const fx_spill_t &spill, long n) {
  fx_plan_t side;
  side.columns = {TY_EVAL_I64, TY_EVAL_I64};
  side.out_cols = {0, 1};
  fx_join_plan_t plan;
  plan.probe_columns = plan.build_columns = side.columns;
  plan.probe_keys = plan.build_keys = {0};
  plan.memory_limit = 3000;
  plan.spill = spill;
  fx_plan_t agg;
  agg.columns.assign(4, TY_EVAL_I64);
  agg.group_cols = {0};
  agg.aggs = {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_MAX, 3}};
  agg.memory_limit = 3000;
  agg.spill = spill;
  mem_source_t build = rows_of(200, 200), probe = rows_of(250, 200);
  outcome_t o;
  o.rows = -1;
  fx_exec_t *b = nullptr, *p = nullptr, *x = nullptr;
  fx_join_t *j = nullptr;
  fail_in = n;
  // The build side opens first: if the probe's fails, the host closes it.
  const bool has_build = 0 == fx_open(side, mem_src(build), b);
  const bool has_probe = has_build && 0 == fx_open(side, mem_src(probe), p);
  if (has_probe) {
    if (0 == fx_join_open(plan, fx_exec_source(b, nullptr),
                          fx_exec_source(p, nullptr), j) &&
        0 == fx_open(agg, fx_join_source(j, nullptr), x))
      o.rows = count_rows(x, fx_next);
    fx_close(x);
  } else if (has_build) {
    const fx_source_t src = fx_exec_source(b, nullptr);
    src.close(src.ctx);
  }
  o.hit = fail_in < 0;
  fail_in = -1;
  CHECK(1 == build.closed);
  CHECK((has_build ? 1 : 0) == probe.closed);
  return o;
}

/* Compile and run the same group by over a join as one tree, with the n-th
 * allocation of fx failing. */
outcome_t run_tree(const fx_spill_t &spill, long n) {
  const char *text = "(plan (join inner [[k l]]\n"
                     "        (plan [k:i64 x:i64] (out k x))\n"
                     "        (plan [l:i64 y:i64] (out l y)))\n"
                     "  (group [k] (count) (max y)))";
  mem_source_t build = rows_of(200, 200), probe = rows_of(250, 200);
  const std::vector<fx_source_t> sources = {mem_src(probe), mem_src(build)};
  fx_tree_env_t env;
  env.memory_limit = 6000;
  env.spill = spill;
  outcome_t o;
  o.rows = -1;
  fx_exec_t *x = nullptr;
  bool opens = false;
  {
    fx_tree_t tree;
    fail_in = n;
    opens = 0 == fx_tree_compile(text, strlen(text), tree);
    if (opens && 0 == fx_tree_open(tree, env, sources, x))
      o.rows = count_rows(x, fx_next);
    fx_close(x);
    o.hit = fail_in < 0;
    fail_in = -1;
  }
  CHECK((opens ? 1 : 0) == build.closed);
  CHECK((opens ? 1 : 0) == probe.closed);
  return o;
}

} // namespace

// Verify a failed allocation at any point of a join or an aggregation that
// spills, or of a chain or a tree of both, is FX_ERR_NOMEM, and leaves no
// memory and no file (ISSUE.md 1.30).
// 1. Run each once with no failure: it spills, and gives its rows.
// 2. For n from 0, run it with its n-th allocation failing, until n is past
//    the last.
// 3. Confirm each run failed with FX_ERR_NOMEM, closed its sources, freed
//    every block and deleted every file, and that the last gave the rows.
TEST_CASE("nomem: a join and an aggregation that spill") {
  const auto runs = {
      std::make_pair(run_join, 250L), std::make_pair(run_groups, 200L),
      std::make_pair(run_chain, 200L), std::make_pair(run_tree, 200L)};
  for (const auto &[run, rows] : runs) {
    INFO("rows ", rows);
    fake_spill_t fake;
    fx_spill_t spill = spill_of(fake);
    spill.gone = nullptr; /* it must not fail, and the fake's allocates */
    // 1.
    CHECK(rows == run(spill, -1).rows);
    REQUIRE(fake.grows > 16);
    // 2.
    long n = 0;
    for (;; ++n) {
      const long before = blocks;
      const outcome_t o = run(spill, n);
      const long after = blocks;
      if (!o.hit) {
        CHECK(rows == o.rows);
        break;
      }
      // 3.
      INFO("allocation ", n);
      REQUIRE(-1 == o.rows);
      REQUIRE(FX_ERR_NOMEM == fx_errnum());
      REQUIRE(before == after);
      REQUIRE(0 == fake.live());
    }
    CHECK(n > 500);
  }
}

// Verify a semi and an anti join of a hot key keep one row of it, and so stay
// near the memory limit, where an inner join needs every row (ISSUE.md 2.29).
// 1. Make a build side of 200,000 rows of one key, 9.6 MB in memory, and a
//    probe side of 100 rows, one of them of that key.
// 2. Join with a limit of 64 KB, and take the most memory the join had: the
//    buffers of its files are the larger part. Join with a limit of 150 bytes
//    too, which not one row fits, so that the rows go to the last level.
// 3. Confirm the rows, that a semi and an anti join stay under 4 MB, and that
//    an inner join, the control, does not.
TEST_CASE("nomem: a semi or an anti join of a hot key keeps one row") {
  const auto cases = {std::make_pair(FX_JOIN_SEMI, 1L),
                      std::make_pair(FX_JOIN_ANTI, 99L),
                      std::make_pair(FX_JOIN_INNER, 200000L)};
  for (const auto &[kind, rows] : cases) {
    for (const uint64_t limit : {64 << 10, 150}) {
      INFO("kind ", kind, " limit ", limit);
      fake_spill_t fake;
      fx_join_plan_t plan;
      plan.kind = kind;
      plan.probe_columns = plan.build_columns = {TY_EVAL_I64, TY_EVAL_I64};
      plan.probe_keys = plan.build_keys = {0};
      plan.memory_limit = limit;
      plan.spill = spill_of(fake);
      plan.spill.gone = nullptr; /* the fake's keeps a list, which is memory */
      mem_source_t build = rows_of(200000, 1), probe = rows_of(100, 100);
      const long before = bytes;
      peak = bytes;
      fx_join_t *j = nullptr;
      REQUIRE(0 == fx_join_open(plan, mem_src(build), mem_src(probe), j));
      CHECK(rows == count_rows(j, fx_join_next));
      fx_join_close(j);
      const long took = peak - before;
      INFO("took ", took);
      CHECK((FX_JOIN_INNER == kind) == (took > 4L << 20));
      CHECK(before == bytes);
      CHECK(0 == fake.live());
    }
  }
}

/* Join a build side of keys with a probe of two rows, one of key 0, under a
 * limit and with no spill. Give the rows of the result, or -1 if the join
 * fails. Return the most memory the join had. */
static long peak_of_join(fx_join_kind_t kind, uint64_t limit,
                         const std::vector<int32_t> &keys, long &rows) {
  fx_join_plan_t plan;
  plan.kind = kind;
  plan.probe_columns = plan.build_columns = {TY_EVAL_I32};
  plan.probe_keys = plan.build_keys = {0};
  plan.memory_limit = limit;
  mem_source_t build, probe;
  for (size_t i = 0; i < keys.size(); i += 1000) {
    const size_t end = std::min(keys.size(), i + 1000);
    mem_batch_t b;
    b.n = static_cast<uint32_t>(end - i);
    b.cols = {
        col_of(std::vector<int32_t>(keys.begin() + i, keys.begin() + end))};
    build.batches.push_back(b);
  }
  mem_batch_t b;
  b.n = 2;
  b.cols = {col_of(std::vector<int32_t>{0, -1})};
  probe.batches.push_back(b);
  const long before = bytes;
  peak = bytes;
  fx_join_t *j = nullptr;
  REQUIRE(0 == fx_join_open(plan, mem_src(build), mem_src(probe), j));
  rows = count_rows(j, fx_join_next);
  fx_join_close(j);
  return peak - before;
}

// Verify a semi and an anti join that drop repeated keys stay under the memory
// limit, with the table they drop them with counted (ISSUE.md 2.56).
// 1. Make a build side of 45,439 rows of key 0, which pass the limit once, and
//    then a row of each of 200 keys, so that every partition has a block.
// 2. Join with a limit of 1,280 KiB and no spill, and take the most memory the
//    join had. Do so with a build side of one row: that is the join's other
//    memory, and one block.
// 3. Confirm the difference is within the limit, and is more than half of it.
TEST_CASE("nomem: a semi or an anti join frees the table of repeated keys") {
  // 1.
  std::vector<int32_t> keys(45439, 0);
  for (int32_t k = 1; k <= 200; ++k)
    keys.push_back(k);
  for (const fx_join_kind_t kind : {FX_JOIN_SEMI, FX_JOIN_ANTI}) {
    // 2.
    constexpr long LIMIT = 1280 << 10;
    long rows = 0, base_rows = 0;
    const long took = peak_of_join(kind, LIMIT, keys, rows) -
                      peak_of_join(kind, LIMIT, {0}, base_rows);
    // 3.
    INFO("kind ", kind, ", took ", took);
    CHECK(1 == rows);
    CHECK(1 == base_rows);
    CHECK(took <= LIMIT);
    CHECK(took > LIMIT / 2);
  }
}

// Verify a join stays under the memory limit when its table doubles while rows
// fill blocks that it has (ISSUE.md 2.57).
// 1. Make a build side of 20,480 rows of key 0, and then a row of each of
//    1,500 other keys. The table doubles after row 21,845, when each partition
//    has a block with room.
// 2. Join it with each kind, with a limit of 1,280 KiB and no spill. Take the
//    most memory the join had, less that of a build side of one row.
// 3. Confirm the memory is within the limit. A semi and an anti join drop
//    the repeated keys and give their row. The others fail with FX_ERR_LIMIT.
TEST_CASE("nomem: a join tests the limit when its table doubles") {
  // 1.
  std::vector<int32_t> keys(20480, 0);
  for (int32_t k = 1; k <= 1500; ++k)
    keys.push_back(k);
  for (const fx_join_kind_t kind : {FX_JOIN_INNER, FX_JOIN_LEFT, FX_JOIN_RIGHT,
                                    FX_JOIN_FULL, FX_JOIN_SEMI, FX_JOIN_ANTI}) {
    // 2.
    constexpr long LIMIT = 1280 << 10;
    long rows = 0, base_rows = 0;
    const long base = peak_of_join(kind, LIMIT, {0}, base_rows);
    const long took = peak_of_join(kind, LIMIT, keys, rows) - base;
    const int err = rows < 0 ? fx_errnum() : 0;
    // 3.
    INFO("kind ", kind, ", took ", took);
    CHECK(took <= LIMIT);
    CHECK(took > LIMIT / 2);
    if (FX_JOIN_SEMI == kind || FX_JOIN_ANTI == kind) {
      CHECK(1 == rows);
    } else {
      CHECK(-1 == rows);
      CHECK(FX_ERR_LIMIT == err);
    }
  }
}

// Verify that a batch of a filter, a calc and aggregates allocates nothing
// once the plan runs (ISSUE.md 2.45).
// 1. Run the plan over 10 batches of 50 rows, and over 100.
// 2. Confirm both made the same number of allocations.
TEST_CASE("nomem: a batch makes no allocation") {
  const std::string text =
      "(plan [k:i64 v:i64] (calc w (add.i64.vs v 1)) "
      "(filter (cmp.lt.i64.vs k 5)) (agg (count) (min w) (max v)))";
  long made[2];
  for (int i = 0; i < 2; ++i) {
    // 1.
    fx_plan_t plan;
    REQUIRE(0 == fx_plan_compile(text.data(), text.size(), plan));
    mem_source_t src = rows_of(0 == i ? 500 : 5000, 10);
    fx_exec_t *x = nullptr;
    REQUIRE(0 == fx_open(plan, mem_src(src), x));
    const long before = takes;
    CHECK(1 == count_rows(x, fx_next));
    made[i] = takes - before;
    fx_close(x);
  }
  // 2.
  CHECK(made[0] == made[1]);
}
