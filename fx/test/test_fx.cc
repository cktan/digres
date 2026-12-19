/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_fx.cc -- the executor on batches in memory: the filter, the
 * aggregates, the rows given, errors, and the source's life.
 */
#include <math.h>

#include "doctest.h"

#include "fx.h"
#include "mem_source.h"

static const char *LT_20000 =
    "(fn [x:i32.v] (cmp.lt.i32.v x (splat.i32 20000)))";

/* A batch of the columns given, n rows, no dead row. */
static mem_batch_t batch_of(std::vector<mem_col_t> cols,
                            std::vector<uint8_t> dead = {}) {
  mem_batch_t b;
  b.n = cols[0].n;
  b.cols = std::move(cols);
  b.dead = std::move(dead);
  return b;
}

/* A plan of columns whose aggregates are given. */
static fx_plan_t agg_plan(std::vector<fx_type_t> columns,
                          std::vector<fx_agg_t> aggs) {
  fx_plan_t p;
  p.columns = std::move(columns);
  p.aggs = std::move(aggs);
  return p;
}

// Verify that count(*) counts the rows that are live and pass the filter,
// across batches, with null rows dropped by a comparison.
// 1. Make two batches of one int4 column: a dead row, a null, and bounds.
// 2. Count with no filter: every live row, null included.
// 3. Count with "x < 20000": the null, 20000 and 30000 are out.
TEST_CASE("fx: count(*) with a filter") {
  // 1.
  mem_source_t s1, s2;
  for (mem_source_t *s : {&s1, &s2}) {
    s->batches.push_back(batch_of(
        {col_of<int32_t>({1, 5, 10, 20000, 30000}, {1})}, {1, 0, 0, 0, 0}));
    s->batches.push_back(batch_of({col_of<int32_t>({-3, 7})}));
  }
  fx_plan_t plan = agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR}});

  // 2.
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(plan, mem_src(s1), x));
  REQUIRE(0 == fx_next(x, r));
  REQUIRE(1 == r.n);
  CHECK(TY_EVAL_I64 == r.cols[0].type);
  CHECK(6 == result_at<int64_t>(r.cols[0], 0));
  CHECK(1 == fx_next(x, r));
  fx_close(x);
  CHECK(1 == s1.closed);

  // 3.
  plan.filter = LT_20000;
  plan.filter_cols = {0};
  REQUIRE(0 == fx_open(plan, mem_src(s2), x));
  REQUIRE(0 == fx_next(x, r));
  CHECK(3 == result_at<int64_t>(r.cols[0], 0));
  fx_close(x);
}

// Verify count(col), sum, min and max skip nulls, and give null when no
// row had a value.
// 1. Aggregate a column of two batches with one null.
// 2. Aggregate a column whose every row is null.
// 3. Aggregate rows that a filter drops entirely.
// 4. Sum an int2 column past its range: the result is an int8.
TEST_CASE("fx: aggregates and nulls") {
  fx_plan_t plan = agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR},
                                            {FX_AGG_COUNT, 0},
                                            {FX_AGG_SUM, 0},
                                            {FX_AGG_MIN, 0},
                                            {FX_AGG_MAX, 0}});
  fx_exec_t *x;
  fx_result_t r;

  // 1.
  mem_source_t s;
  s.batches.push_back(batch_of({col_of<int32_t>({4, -2, 9, 7}, {3})}));
  s.batches.push_back(batch_of({col_of<int32_t>({100})}));
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  REQUIRE(0 == fx_next(x, r));
  CHECK(5 == result_at<int64_t>(r.cols[0], 0));
  CHECK(4 == result_at<int64_t>(r.cols[1], 0));
  CHECK(111 == result_at<int64_t>(r.cols[2], 0));
  CHECK(TY_EVAL_I64 == r.cols[2].type);
  CHECK(-2 == result_at<int32_t>(r.cols[3], 0));
  CHECK(TY_EVAL_I32 == r.cols[3].type);
  CHECK(100 == result_at<int32_t>(r.cols[4], 0));
  for (int k = 0; k < 5; ++k)
    CHECK(0 == r.cols[k].flags[0]);
  fx_close(x);

  // 2.
  mem_source_t s2;
  s2.batches.push_back(batch_of({col_of<int32_t>({1, 2}, {0, 1})}));
  REQUIRE(0 == fx_open(plan, mem_src(s2), x));
  REQUIRE(0 == fx_next(x, r));
  CHECK(2 == result_at<int64_t>(r.cols[0], 0));
  CHECK(0 == result_at<int64_t>(r.cols[1], 0));
  CHECK(0 == r.cols[1].flags[0]);
  for (int k = 2; k < 5; ++k)
    CHECK(TY_VEC_NULL == r.cols[k].flags[0]);
  fx_close(x);

  // 3.
  mem_source_t s3;
  s3.batches.push_back(batch_of({col_of<int32_t>({20000, 30000})}));
  plan.filter = LT_20000;
  plan.filter_cols = {0};
  REQUIRE(0 == fx_open(plan, mem_src(s3), x));
  REQUIRE(0 == fx_next(x, r));
  CHECK(0 == result_at<int64_t>(r.cols[0], 0));
  CHECK(TY_VEC_NULL == r.cols[2].flags[0]);
  CHECK(1 == fx_next(x, r));
  fx_close(x);

  // 4.
  mem_source_t s4;
  s4.batches.push_back(batch_of({col_of<int16_t>({32767, 32767})}));
  REQUIRE(0 ==
          fx_open(agg_plan({TY_EVAL_I16}, {{FX_AGG_SUM, 0}}), mem_src(s4), x));
  REQUIRE(0 == fx_next(x, r));
  CHECK(65534 == result_at<int64_t>(r.cols[0], 0));
  fx_close(x);
}

// Verify min and max of floats put NaN above every number.
// 1. Aggregate a double column with a NaN in it.
// 2. Confirm min is the least number and max is NaN.
TEST_CASE("fx: float min and max with NaN") {
  // 1.
  mem_source_t s;
  s.batches.push_back(batch_of({col_of<double>({1.0, NAN, 3.0})}));
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 ==
          fx_open(agg_plan({TY_EVAL_F64}, {{FX_AGG_MIN, 0}, {FX_AGG_MAX, 0}}),
                  mem_src(s), x));
  REQUIRE(0 == fx_next(x, r));

  // 2.
  CHECK(1.0 == result_at<double>(r.cols[0], 0));
  CHECK(isnan(result_at<double>(r.cols[1], 0)));
  fx_close(x);
}

// Verify a plan of columns gives the rows that pass, in the order asked
// for, from flat and dictionary columns, and skips a batch with no row.
// 1. Make three batches of an int4 and a double column.
// 2. Read them with "x < 4", giving the double first.
// 3. Confirm each batch's rows, and that the last batch gives nothing.
TEST_CASE("fx: rows that pass") {
  // 1.
  mem_source_t s;
  s.batches.push_back(batch_of(
      {col_of<int32_t>({1, 2, 3, 4}), col_of<double>({1.5, 2.5, 3.5, 4.5})},
      {0, 1, 0, 0}));
  s.batches.push_back(batch_of({dict_of<int32_t>({10, 3, -5}, {0, 1, 2, 1}),
                                col_of<double>({0, 0, 0, 0})}));
  s.batches.push_back(batch_of({col_of<int32_t>({50}), col_of<double>({9})}));
  fx_plan_t plan;
  plan.columns = {TY_EVAL_I32, TY_EVAL_F64};
  plan.filter = "(fn [x:i32.v] (cmp.lt.i32.v x (splat.i32 4)))";
  plan.filter_cols = {0};
  plan.out_cols = {1, 0};

  // 2.
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  REQUIRE(0 == fx_next(x, r));

  // 3.
  REQUIRE(2 == r.n);
  CHECK(TY_EVAL_F64 == r.cols[0].type);
  CHECK(TY_EVAL_I32 == r.cols[1].type);
  CHECK(1.5 == result_at<double>(r.cols[0], 0));
  CHECK(3.5 == result_at<double>(r.cols[0], 1));
  CHECK(1 == result_at<int32_t>(r.cols[1], 0));
  CHECK(3 == result_at<int32_t>(r.cols[1], 1));
  REQUIRE(0 == fx_next(x, r));
  REQUIRE(3 == r.n);
  CHECK(3 == result_at<int32_t>(r.cols[1], 0));
  CHECK(-5 == result_at<int32_t>(r.cols[1], 1));
  CHECK(3 == result_at<int32_t>(r.cols[1], 2));
  CHECK(1 == fx_next(x, r));
  fx_close(x);
}

// Verify a null row stays a null row in the rows given, and a dead row
// does not.
// 1. Read an int4 column of three rows, one null and one dead, no filter.
// 2. Confirm two rows come, and the second is null.
TEST_CASE("fx: null rows are given") {
  // 1.
  mem_source_t s;
  s.batches.push_back(batch_of({col_of<int32_t>({7, 8, 9}, {1})}, {0, 0, 1}));
  fx_plan_t plan;
  plan.columns = {TY_EVAL_I32};
  plan.out_cols = {0};
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  REQUIRE(0 == fx_next(x, r));

  // 2.
  REQUIRE(2 == r.n);
  CHECK(7 == result_at<int32_t>(r.cols[0], 0));
  CHECK(0 == r.cols[0].flags[0]);
  CHECK(TY_VEC_NULL == r.cols[0].flags[1]);
  fx_close(x);
}

// Verify a row that fails in the filter fails the statement, and a dead
// row that would fail does not.
// 1. Filter "x / y > 0" on a batch where row 1 divides by zero.
// 2. Confirm the error is ty's DIVZERO, with the row.
// 3. Run it again with row 1 dead, and confirm the count.
TEST_CASE("fx: a failing row") {
  fx_plan_t plan = agg_plan({TY_EVAL_I32, TY_EVAL_I32}, {{FX_AGG_COUNT_STAR}});
  plan.filter =
      "(fn [x:i32.v y:i32.v] (cmp.gt.i32.v (div.i32.v x y) (splat.i32 0)))";
  plan.filter_cols = {0, 1};

  // 1.
  mem_source_t s;
  s.batches.push_back(
      batch_of({col_of<int32_t>({4, 6, 8}), col_of<int32_t>({2, 0, 2})}));
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));

  // 2.
  CHECK(-1 == fx_next(x, r));
  CHECK(FX_ERR_EVAL == fx_errnum());
  CHECK(TY_ERR_DIVZERO == fx_errty());
  CHECK(1 == fx_eval_row());
  CHECK(-1 == fx_next(x, r));
  fx_close(x);
  CHECK(1 == s.closed);

  // 3.
  mem_source_t s2;
  s2.batches.push_back(batch_of(
      {col_of<int32_t>({4, 6, 8}), col_of<int32_t>({2, 0, 2})}, {0, 1, 0}));
  REQUIRE(0 == fx_open(plan, mem_src(s2), x));
  REQUIRE(0 == fx_next(x, r));
  CHECK(2 == result_at<int64_t>(r.cols[0], 0));
  fx_close(x);
}

// Verify a plan that does not fit is refused, and the source is closed
// each time.
// 1. Open plans that name a missing column, read a column as the wrong
//    type, return a scalar, mix aggregates with columns, or sum an int8.
// 2. Confirm each fails with its code and closes the source once.
TEST_CASE("fx: bad plans") {
  struct bad_t {
    fx_plan_t plan;
    fx_errnum_t code;
  };
  std::vector<bad_t> bad;
  fx_plan_t base = agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR}});

  // 1.
  bad.push_back({agg_plan({}, {{FX_AGG_COUNT_STAR}}), FX_ERR_INVALID});
  bad.push_back({agg_plan({TY_EVAL_I32}, {{FX_AGG_MIN, 3}}), FX_ERR_INVALID});
  fx_plan_t wrong = base;
  wrong.filter = "(fn [x:i64.v] (cmp.lt.i64.v x (splat.i64 1)))";
  wrong.filter_cols = {0};
  bad.push_back({wrong, FX_ERR_INVALID});
  fx_plan_t scalar = base;
  scalar.filter = "(fn [x:i32.v] (cmp.lt.i32 1 2))";
  scalar.filter_cols = {0};
  bad.push_back({scalar, FX_ERR_INVALID});
  fx_plan_t junk = base;
  junk.filter = "(fn [x:i32.v] (nope x))";
  junk.filter_cols = {0};
  bad.push_back({junk, FX_ERR_INVALID});
  fx_plan_t both = base;
  both.out_cols = {0};
  bad.push_back({both, FX_ERR_INVALID});
  bad.push_back(
      {agg_plan({TY_EVAL_I64}, {{FX_AGG_SUM, 0}}), FX_ERR_UNSUPPORTED});

  // 2.
  for (const bad_t &b : bad) {
    mem_source_t s;
    fx_exec_t *x = nullptr;
    CHECK(-1 == fx_open(b.plan, mem_src(s), x));
    CHECK(b.code == fx_errnum());
    CHECK(nullptr == x);
    CHECK(1 == s.closed);
  }
}

// Verify a source's failure is the statement's, with its message, and that
// the source is closed once.
// 1. Aggregate over a source whose second batch fails to read.
// 2. Confirm the code and the message are the source's.
// 3. Close the execution, and confirm one close of the source.
TEST_CASE("fx: a source that fails") {
  // 1.
  mem_source_t s;
  s.batches.push_back(batch_of({col_of<int32_t>({1})}));
  s.batches.push_back(batch_of({col_of<int32_t>({2})}));
  s.fail_at = 1;
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR}}),
                       mem_src(s), x));

  // 2.
  CHECK(-1 == fx_next(x, r));
  CHECK(FX_ERR_SOURCE == fx_errnum());
  CHECK(std::string("the disk is gone") == fx_errmsg());

  // 3.
  fx_close(x);
  CHECK(1 == s.closed);
}

// Verify the result types a plan will give, before it runs.
// 1. Ask for the types of count(*), sum(int2) and min(double).
// 2. Confirm int8, int8 and double, and that a bad plan is refused.
TEST_CASE("fx: result types") {
  // 1.
  std::vector<fx_type_t> types;
  fx_plan_t plan =
      agg_plan({TY_EVAL_I16, TY_EVAL_F64},
               {{FX_AGG_COUNT_STAR}, {FX_AGG_SUM, 0}, {FX_AGG_MIN, 1}});

  // 2.
  REQUIRE(0 == fx_result_types(plan, types));
  REQUIRE(3 == types.size());
  CHECK(TY_EVAL_I64 == types[0]);
  CHECK(TY_EVAL_I64 == types[1]);
  CHECK(TY_EVAL_F64 == types[2]);
  plan.aggs.push_back({FX_AGG_SUM, 5});
  CHECK(-1 == fx_result_types(plan, types));
}

// Verify a filter whose value does not come from a column cannot raise an
// error for rows that are not visible.
// 1. Make a filter that rebinds its column to a constant and divides by 0.
// 2. Run it on a batch whose every row is dead: no error, a count of 0.
// 3. Run it on a batch with one live row: the error is the statement's.
TEST_CASE("fx: a constant error and dead rows") {
  // 1.
  fx_plan_t plan = agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR}});
  plan.filter = "(fn [x:i32.v] (let [x (splat.i32 1)]"
                " (cmp.gt.i32.v (div.i32.v x (splat.i32 0)) (splat.i32 0))))";
  plan.filter_cols = {0};

  // 2.
  mem_source_t s;
  s.batches.push_back(batch_of({col_of<int32_t>({4, 6, 8})}, {1, 1, 1}));
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  REQUIRE(0 == fx_next(x, r));
  CHECK(0 == result_at<int64_t>(r.cols[0], 0));
  fx_close(x);

  // 3.
  mem_source_t s2;
  s2.batches.push_back(batch_of({col_of<int32_t>({4, 6, 8})}, {1, 0, 1}));
  REQUIRE(0 == fx_open(plan, mem_src(s2), x));
  CHECK(-1 == fx_next(x, r));
  CHECK(FX_ERR_EVAL == fx_errnum());
  CHECK(TY_ERR_DIVZERO == fx_errty());
  fx_close(x);
}

// Verify a tie of min or max keeps the later value, as PostgreSQL's
// transition functions do, so that -0.0 and 0.0 follow row order.
// 1. Aggregate -0.0 then 0.0 of a double, and of a float.
// 2. Confirm min and max are 0.0, the second.
// 3. Aggregate 0.0 then -0.0, and confirm -0.0, the second.
TEST_CASE("fx: min and max of signed zeros") {
  fx_exec_t *x;
  fx_result_t r;

  // 1.
  mem_source_t s;
  s.batches.push_back(
      batch_of({col_of<double>({-0.0, 0.0}), col_of<float>({-0.0f, 0.0f})}));
  REQUIRE(0 == fx_open(agg_plan({TY_EVAL_F64, TY_EVAL_F32}, {{FX_AGG_MIN, 0},
                                                             {FX_AGG_MAX, 0},
                                                             {FX_AGG_MIN, 1},
                                                             {FX_AGG_MAX, 1}}),
                       mem_src(s), x));
  REQUIRE(0 == fx_next(x, r));

  // 2.
  CHECK_FALSE(std::signbit(result_at<double>(r.cols[0], 0)));
  CHECK_FALSE(std::signbit(result_at<double>(r.cols[1], 0)));
  CHECK_FALSE(std::signbit(result_at<float>(r.cols[2], 0)));
  CHECK_FALSE(std::signbit(result_at<float>(r.cols[3], 0)));
  fx_close(x);

  // 3.
  mem_source_t s2;
  s2.batches.push_back(batch_of({col_of<double>({0.0, -0.0})}));
  REQUIRE(0 ==
          fx_open(agg_plan({TY_EVAL_F64}, {{FX_AGG_MIN, 0}, {FX_AGG_MAX, 0}}),
                  mem_src(s2), x));
  REQUIRE(0 == fx_next(x, r));
  CHECK(std::signbit(result_at<double>(r.cols[0], 0)));
  CHECK(std::signbit(result_at<double>(r.cols[1], 0)));
  fx_close(x);
}
