/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_fx.cc -- the executor on batches in memory: the filter, the
 * aggregates, the rows given, errors, and the source's life.
 */
#include <math.h>

#include <algorithm>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <tuple>

#include "doctest.h"

#include "fake_spill.h"
#include "fx.h"
#include "fx_internal.h"
#include "mem_source.h"

static const char *LT_20000 =
    "(fn [x:i32.v] (cmp.lt.i32.vv x (splat.i32 20000)))";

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

// Verify that several readers of one column each see the rows of their batch
// that are live at that point: its flags are merged once for them all
// (ISSUE.md 2.45).
// 1. Make batches of one size: dead rows and nulls, neither, every row
//    dropped by the filter, and nulls in other rows.
// 2. Run five aggregates of a column and two of a calc of it, with a filter
//    of the same column and with none.
// 3. Confirm the results are those of a loop over the rows.
TEST_CASE("fx: a column that is read many times") {
  struct rows_t {
    std::vector<int32_t> x;
    std::vector<uint32_t> nulls;
    std::vector<uint8_t> dead;
  };
  // 1.
  const std::vector<rows_t> batches = {
      {{1, 60, 3, 70, 5, 6}, {0, 3}, {0, 0, 1, 0, 0, 1}},
      {{11, 12, 80, 14, 90, 16}, {}, {}},
      {{100, 101, 102, 103, 104, 105}, {}, {}},
      {{21, 22, 23, 24, 25, 99}, {2, 5}, {}}};
  // 2.
  for (const bool filtered : {false, true}) {
    INFO("filtered ", filtered);
    const std::string text =
        std::string("(plan [x:i32] (calc y (add.i32.vs x 1)) ") +
        (filtered ? "(filter (cmp.lt.i32.vs x 50)) " : "") +
        "(agg (count) (count x) (sum x) (min x) (max x) (count y) (sum y)))";
    fx_plan_t plan;
    REQUIRE(0 == fx_plan_compile(text.data(), text.size(), plan));
    mem_source_t src;
    int64_t rows = 0, count = 0, sum = 0;
    int32_t lo = INT32_MAX, hi = INT32_MIN;
    for (const rows_t &b : batches) {
      src.batches.push_back(batch_of({col_of(b.x, b.nulls)}, b.dead));
      for (uint32_t r = 0; r < b.x.size(); ++r) {
        const bool null =
            std::find(b.nulls.begin(), b.nulls.end(), r) != b.nulls.end();
        if ((!b.dead.empty() && b.dead[r]) ||
            (filtered && (null || b.x[r] >= 50)))
          continue;
        ++rows;
        if (null)
          continue;
        ++count;
        sum += b.x[r];
        lo = std::min(lo, b.x[r]);
        hi = std::max(hi, b.x[r]);
      }
    }
    // 3.
    fx_exec_t *x;
    fx_result_t r;
    REQUIRE(0 == fx_open(plan, mem_src(src), x));
    REQUIRE(0 == fx_next(x, r));
    CHECK(rows == result_at<int64_t>(r.cols[0], 0));
    CHECK(count == result_at<int64_t>(r.cols[1], 0));
    CHECK(sum == result_at<int64_t>(r.cols[2], 0));
    CHECK(lo == result_at<int32_t>(r.cols[3], 0));
    CHECK(hi == result_at<int32_t>(r.cols[4], 0));
    CHECK(count == result_at<int64_t>(r.cols[5], 0));
    CHECK(sum + count == result_at<int64_t>(r.cols[6], 0));
    fx_close(x);
  }
}

/* Aggregate batches of 1 to 40 rows of T, and compare with a loop: one row in
 * three is live and not null, and the others hold the lowest or the highest
 * value of T. */
template <class T> static void check_int_aggs(fx_type_t type) {
  const T low = std::numeric_limits<T>::min();
  const T high = std::numeric_limits<T>::max();
  const bool has_sum = sizeof(T) < 8; /* fx has no sum of an int8 */
  fx_plan_t plan =
      agg_plan({type}, {{FX_AGG_COUNT, 0}, {FX_AGG_MIN, 0}, {FX_AGG_MAX, 0}});
  if (has_sum)
    plan.aggs.push_back({FX_AGG_SUM, 0});
  // The values of the rows that count are about each of these.
  for (const T about : {T(0), T(low + 20), T(high - 20), low, high}) {
    INFO("type ", type, ", about ", static_cast<int64_t>(about));
    mem_source_t src;
    int64_t count = 0, sum = 0;
    T lo = high, hi = low;
    for (uint32_t n = 1; n <= 40; ++n) {
      std::vector<T> v;
      std::vector<uint32_t> nulls;
      std::vector<uint8_t> dead;
      for (uint32_t r = 0; r < n; ++r) {
        const uint32_t kind = (r + n) % 3;
        dead.push_back(1 == kind);
        if (2 == kind)
          nulls.push_back(r);
        if (0 != kind) {
          v.push_back(0 == r % 2 ? low : high);
          continue;
        }
        const bool edge = low == about || high == about;
        v.push_back(edge ? about : static_cast<T>(about + r % 11 - 5));
        ++count;
        if (has_sum)
          sum += v.back();
        lo = std::min(lo, v.back());
        hi = std::max(hi, v.back());
      }
      src.batches.push_back(batch_of({col_of(v, nulls)}, dead));
    }
    fx_exec_t *x;
    fx_result_t r;
    REQUIRE(0 == fx_open(plan, mem_src(src), x));
    REQUIRE(0 == fx_next(x, r));
    CHECK(count == result_at<int64_t>(r.cols[0], 0));
    CHECK(lo == result_at<T>(r.cols[1], 0));
    CHECK(hi == result_at<T>(r.cols[2], 0));
    CHECK(0 == r.cols[1].flags[0]);
    if (has_sum)
      CHECK(sum == result_at<int64_t>(r.cols[3], 0));
    fx_close(x);
  }
}

// Verify the aggregates of integers, which run on vector instructions, skip
// a row that does not count, whatever its value (ISSUE.md 2.54).
// 1. Make batches of 1 to 40 rows, so that each size of a vector's rest is
//    there. Two rows in three are dead or null, and hold the lowest or the
//    highest value of the type.
// 2. Give the rows that count values about 0 and about each end of the type,
//    and the lowest or the highest value alone.
// 3. Confirm count, min, max and sum are those of a loop.
TEST_CASE("fx: integer aggregates and the ends of the type") {
  check_int_aggs<int16_t>(TY_EVAL_I16);
  check_int_aggs<int32_t>(TY_EVAL_I32);
  check_int_aggs<int64_t>(TY_EVAL_I64);
}

/* Add the rows v, each a batch of its own or all in one, to a sum that starts
 * at from, and compare with a loop that tests each row. Return whether the sum
 * was an error. */
template <class T>
static bool check_sum_from(int64_t from, const std::vector<T> &v,
                           const std::vector<uint8_t> &m, bool one_batch) {
  const uint32_t n = static_cast<uint32_t>(v.size());
  int64_t want = from, count = 1;
  bool past = false;
  for (uint32_t r = 0; r < n && !past; ++r) {
    if (0 != m[r])
      continue;
    past = __builtin_add_overflow(want, static_cast<int64_t>(v[r]), &want);
    ++count;
  }
  cell_t c = {1, from, 0};
  int rc = 0;
  const uint32_t step = one_batch ? n : 1;
  for (uint32_t r = 0; r < n && 0 == rc; r += step)
    rc = fx_sum_ints(c, step, &v[r], &m[r]);
  CHECK(past == (0 != rc));
  if (0 != rc) {
    CHECK(FX_ERR_EVAL == fx_errnum());
    CHECK(TY_ERR_RANGE == fx_errty());
  } else {
    CHECK(want == c.i);
    CHECK(count == c.count);
  }
  return past;
}

/* Check the sums of T that start near each end of an int8. */
template <class T> static void check_sum_ends() {
  const T lo = std::numeric_limits<T>::min();
  const T hi = std::numeric_limits<T>::max();
  const int64_t low = std::numeric_limits<int64_t>::min();
  const int64_t high = std::numeric_limits<int64_t>::max();
  const std::vector<std::vector<T>> rows = {
      {-1, 1}, {1, -1}, {lo, hi, 1}, {hi, lo, 1}, {lo, lo, lo}, {hi, hi, hi}};
  int past = 0, fit = 0;
  for (const std::vector<T> &v : rows) {
    for (size_t skip = 0; skip <= v.size(); ++skip) {
      std::vector<uint8_t> m(v.size(), 0);
      if (skip < v.size())
        m[skip] = TY_VEC_NULL;
      for (const int64_t by :
           {int64_t(0), int64_t(1), int64_t(hi), -int64_t(lo), -3 * int64_t(lo),
            -3 * int64_t(lo) + 1}) {
        for (const int64_t from : {low + by, high - by}) {
          INFO("from ", from, ", skip ", skip, ", first ", int64_t(v[0]));
          const bool a = check_sum_from(from, v, m, true);
          CHECK(a == check_sum_from(from, v, m, false));
          ++(a ? past : fit);
        }
      }
    }
  }
  CHECK(past > 20);
  CHECK(fit > 20);
}

// Verify a sum of integers that passes an int8 is an error at the same row,
// however the rows are cut into batches (ISSUE.md 1.134).
// 1. Start a sum at, and near, each end of an int8: 2^32 rows would take it
//    there.
// 2. Add a few rows that pass the end and come back, or that do not pass it,
//    in one batch and in a batch for each row. One of them may be null.
// 3. Confirm the error, or the sum and the count, are those of a loop.
TEST_CASE("fx: an integer sum at the ends of an int8") {
  check_sum_ends<int16_t>();
  check_sum_ends<int32_t>();
}

// Verify a filter drops the rows that are false, null or dead, and no other,
// in a batch of any size: its loop runs on vector instructions (ISSUE.md
// 2.55).
// 1. Make batches of 1 to 40 rows, so that each size of a vector's rest is
//    there, with a number of its own for each row. By its size, a batch has
//    dead rows and nulls, nulls alone, or neither.
// 2. Run a filter that can be null, one that cannot, and a constant, whose
//    result has no mark of a dead row. Give the rows that pass.
// 3. Confirm the rows are those of a loop, and so is the count of the rows
//    removed.
TEST_CASE("fx: a filter on batches of each size") {
  enum filter_t { GE_20, IS_NULL, ALL };
  const auto cases = {std::make_pair("(cmp.ge.i32.vs x 20)", GE_20),
                      std::make_pair("(isnull.i32.v x)", IS_NULL),
                      std::make_pair("(let [x (splat.bool true)] x)", ALL)};
  for (const auto &[filter, kind] : cases) {
    INFO("filter ", filter);
    const std::string text =
        std::string("(plan [x:i32 id:i32] (filter ") + filter + ") (out id))";
    fx_plan_t plan;
    REQUIRE(0 == fx_plan_compile(text.data(), text.size(), plan));
    // 1.
    mem_source_t src;
    std::vector<int32_t> want, got;
    uint64_t live = 0;
    int32_t id = 0;
    for (uint32_t n = 1; n <= 40; ++n) {
      std::vector<int32_t> x, ids;
      std::vector<uint32_t> nulls;
      std::vector<uint8_t> dead;
      for (uint32_t r = 0; r < n; ++r, ++id) {
        x.push_back(id * 7 % 40);
        ids.push_back(id);
        const bool is_dead = 1 == n % 3 && 0 == id % 5;
        const bool null = 0 != n % 3 && 0 == id % 7;
        dead.push_back(is_dead ? TY_VEC_NOTVALID : 0);
        if (null)
          nulls.push_back(r);
        live += !is_dead;
        const bool pass = GE_20 == kind     ? !null && x.back() >= 20
                          : IS_NULL == kind ? null
                                            : true;
        if (!is_dead && pass)
          want.push_back(id);
      }
      src.batches.push_back(batch_of({col_of(x, nulls), col_of(ids)}, dead));
      if (1 != n % 3)
        src.batches.back().dead.clear();
    }
    // 2.
    fx_exec_t *x;
    fx_result_t r;
    REQUIRE(0 == fx_open(plan, mem_src(src), x));
    int rc;
    while (0 == (rc = fx_next(x, r))) {
      for (uint32_t i = 0; i < r.n; ++i)
        got.push_back(result_at<int32_t>(r.cols[0], i));
    }
    // 3.
    CHECK(1 == rc);
    CHECK(want == got);
    fx_stats_t st;
    fx_exec_stats(x, st);
    CHECK(live - want.size() == st.rows_removed);
    fx_close(x);
  }
}

// Verify count, min and max of an int8 with no key, where a batch, or every
// batch, is null (ISSUE.md 8.6).
// 1. Aggregate a batch of nulls, a batch with nulls among values past the
//    range of an int4, and a batch of nulls: the values' results.
// 2. Aggregate the batches of nulls alone: a count of 0, and null for the two
//    others.
TEST_CASE("fx: an int8 with no key, and batches of nulls") {
  const fx_plan_t plan = agg_plan(
      {TY_EVAL_I64}, {{FX_AGG_COUNT, 0}, {FX_AGG_MIN, 0}, {FX_AGG_MAX, 0}});
  const int64_t big = int64_t{1} << 40;
  const mem_batch_t nulls = batch_of({col_of<int64_t>({-9, 9}, {0, 1})});
  for (const bool values : {true, false}) {
    INFO("values ", values);
    mem_source_t s;
    s.batches.push_back(nulls);
    if (values)
      s.batches.push_back(batch_of({col_of<int64_t>(
          {-4 * big, 3 * big, -2 * big, 5, 4 * big}, {0, 4})}));
    s.batches.push_back(nulls);
    fx_exec_t *x;
    fx_result_t r;
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    REQUIRE(0 == fx_next(x, r));
    CHECK((values ? 3 : 0) == result_at<int64_t>(r.cols[0], 0));
    CHECK(0 == r.cols[0].flags[0]);
    for (int k : {1, 2}) {
      CHECK(TY_EVAL_I64 == r.cols[k].type);
      CHECK((values ? 0 : TY_VEC_NULL) == r.cols[k].flags[0]);
    }
    if (values) {
      CHECK(-2 * big == result_at<int64_t>(r.cols[1], 0));
      CHECK(3 * big == result_at<int64_t>(r.cols[2], 0));
    }
    CHECK(1 == fx_next(x, r));
    fx_close(x);
  }
}

// Verify a calc that nothing reads is not computed, so that a row it would
// fail on gives no error (ISSUE.md 8.6).
// 1. Make a batch where x / y divides by zero, and plans with a calc of it, q,
//    and a calc that reads q, w.
// 2. Run an aggregate, groups and rows that read x alone: no error, and the
//    values of x. Calc w does not make q needed, as nothing reads w.
// 3. Run each with q read, and with w read: both give ty's DIVZERO.
TEST_CASE("fx: a calc that nothing reads") {
  struct form_t {
    const char *head, *tail; /* of the plan, about the column it reads */
    uint32_t rows;           /* it gives */
  };
  const form_t forms[] = {{"(agg (max ", "))", 1},
                          {"(group [x] (max ", "))", 3},
                          {"(out x ", ")", 3}};
  for (const form_t &form : forms) {
    for (const char *read : {"x", "q", "w"}) {
      // 1.
      const std::string text =
          std::string("(plan [x:i64 y:i64] (calc q (div.i64.vv x y)) "
                      "(calc w (add.i64.vs q 1)) ") +
          form.head + read + form.tail + ")";
      CAPTURE(text);
      fx_plan_t plan;
      REQUIRE_MESSAGE(0 == fx_plan_compile(text.data(), text.size(), plan),
                      fx_errmsg());
      mem_source_t s;
      s.batches.push_back(
          batch_of({col_of<int64_t>({4, 6, 8}), col_of<int64_t>({2, 0, 2})}));
      fx_exec_t *x;
      fx_result_t r;
      REQUIRE(0 == fx_open(plan, mem_src(s), x));
      const int rc = fx_next(x, r);
      if ('x' == *read) {
        // 2.
        REQUIRE_MESSAGE(0 == rc, fx_errmsg());
        REQUIRE(form.rows == r.n);
        int64_t most = 0;
        for (uint32_t i = 0; i < r.n; ++i)
          most = std::max(most, result_at<int64_t>(r.cols.back(), i));
        CHECK(8 == most);
      } else {
        // 3.
        CHECK(-1 == rc);
        CHECK(FX_ERR_EVAL == fx_errnum());
        CHECK(TY_ERR_DIVZERO == fx_errty());
      }
      fx_close(x);
      CHECK(1 == s.closed);
    }
  }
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
  plan.filter = "(fn [x:i32.v] (cmp.lt.i32.vv x (splat.i32 4)))";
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

/* A column of n rows of random values of a type, flat or a dictionary, with
 * nulls or none. */
static mem_col_t random_col(std::mt19937 &rng, fx_type_t type, uint32_t n,
                            bool dict, bool nulls) {
  const uint32_t w = fx_type_width(type);
  mem_col_t c;
  c.n = n;
  c.dict_n = dict ? 1 + rng() % 50 : 0;
  c.values.resize(static_cast<size_t>(w) * (dict ? c.dict_n : n));
  for (uint8_t &b : c.values)
    b = static_cast<uint8_t>(rng());
  for (uint32_t r = 0; dict && r < n; ++r)
    c.codes.push_back(static_cast<uint16_t>(rng() % c.dict_n));
  for (uint32_t r = 0; nulls && r < n; ++r)
    c.flags.push_back(0 == rng() % 5 ? TY_VEC_NULL : 0);
  return c;
}

// Verify the rows given are the rows that pass, whatever their share of a
// batch: fx has a way of its own for none, for all and for the rest.
// 1. For batches of several sizes, and for each of several numbers of rows
//    that pass, put the rows that pass in random places. The others are dead
//    or fail the filter.
// 2. Add a column of each type, flat or a dictionary, with nulls or none.
// 3. Run one plan over all the batches, which gives every column, one of them
//    twice, and a calc.
// 4. Compare each result with a plain loop over the batch. A batch with no
//    row that passes gives no result.
// 5. If every row passes, the values of a flat column are the source's own.
TEST_CASE("fx: any share of the rows passes") {
  const std::vector<fx_type_t> types = {
      TY_EVAL_I32, TY_EVAL_I16,  TY_EVAL_I32, TY_EVAL_I64, TY_EVAL_F32,
      TY_EVAL_F64, TY_EVAL_BOOL, TY_EVAL_D64, TY_EVAL_D128};
  std::mt19937 rng(228);
  mem_source_t s;
  std::vector<std::vector<uint32_t>> pass; /* the rows that pass, a batch */
  for (uint32_t n : {1u, 15u, 16u, 17u, 320u, 1000u, FX_BATCH_MAX}) {
    for (uint32_t kept :
         {0u, 1u, n / 16, n / 16 + 1, n / 2, n - 1, n, n, n, n}) {
      // 1.
      std::vector<uint32_t> rows(n);
      std::iota(rows.begin(), rows.end(), 0);
      std::shuffle(rows.begin(), rows.end(), rng);
      std::vector<int32_t> x(n);
      std::vector<uint8_t> dead;
      if (rng() % 2)
        dead.assign(n, 0);
      for (uint32_t i = 0; i < n; ++i) {
        const bool kill = !dead.empty() && rng() % 2;
        x[rows[i]] = static_cast<int32_t>(rng() % 100);
        if (i >= kept && kill)
          dead[rows[i]] = TY_VEC_NOTVALID;
        else if (i >= kept)
          x[rows[i]] += 100;
      }
      rows.resize(kept);
      std::sort(rows.begin(), rows.end());
      pass.push_back(rows);

      // 2.
      std::vector<mem_col_t> cols = {col_of(x)};
      for (size_t c = 1; c < types.size(); ++c)
        cols.push_back(random_col(rng, types[c], n, 0 == rng() % 3, rng() % 2));
      s.batches.push_back(batch_of(std::move(cols), std::move(dead)));
    }
  }

  // 3.
  fx_plan_t plan;
  plan.columns = types;
  plan.filter = "(fn [x:i32.v] (cmp.lt.i32.vv x (splat.i32 100)))";
  plan.filter_cols = {0};
  plan.calcs = {{"(fn [x:i32.v] (cmp.lt.i32.vv x (splat.i32 50)))", {0}}};
  plan.out_cols = {8, 1, 2, 3, 4, 5, 6, 7, 1, 0, 9};
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));

  // 4.
  for (size_t b = 0; b < pass.size(); ++b) {
    const std::vector<uint32_t> &rows = pass[b];
    if (rows.empty())
      continue;
    REQUIRE(0 == fx_next(x, r));
    REQUIRE(rows.size() == r.n);
    REQUIRE(plan.out_cols.size() == r.cols.size());
    const mem_batch_t &batch = s.batches[b];
    for (size_t k = 0; k < r.cols.size(); ++k) {
      const size_t c = plan.out_cols[k];
      const auto *got = static_cast<const uint8_t *>(r.cols[k].values);
      uint32_t wrong = 0;
      if (types.size() == c) {
        // The calc, of the column x.
        CHECK(TY_EVAL_BOOL == r.cols[k].type);
        const auto *v =
            reinterpret_cast<const int32_t *>(batch.cols[0].values.data());
        for (uint32_t i = 0; i < r.n; ++i)
          wrong += (v[rows[i]] < 50) != (0 != got[i]) || r.cols[k].flags[i];
        CHECK(0 == wrong);
        continue;
      }
      CHECK(types[c] == r.cols[k].type);
      const mem_col_t &col = batch.cols[c];
      const size_t w = fx_type_width(types[c]);
      for (uint32_t i = 0; i < r.n; ++i) {
        const uint32_t at = col.dict_n ? col.codes[rows[i]] : rows[i];
        wrong += 0 != memcmp(got + i * w, col.values.data() + at * w, w);
        wrong +=
            r.cols[k].flags[i] != (col.flags.empty() ? 0 : col.flags[rows[i]]);
      }
      CHECK(0 == wrong);
      // 5. A d128 that is not on 16 bytes is copied.
      if (r.n == batch.n && 0 == col.dict_n && TY_EVAL_D128 != types[c])
        CHECK(got == col.values.data());
    }
  }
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

/* One value of T in a dictionary, for two rows whose second has a code past
 * it: the row is dead, or not. Return what a plan that gives the column does.
 */
template <class T> static int run_bad_code(fx_type_t type, T v, bool dead) {
  mem_source_t s;
  s.batches.push_back(
      batch_of({dict_of<T>({v}, {0, 1})},
               {0, static_cast<uint8_t>(dead ? TY_VEC_NOTVALID : 0)}));
  fx_plan_t plan;
  plan.columns = {type};
  plan.out_cols = {0};
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  const int rc = fx_next(x, r);
  if (0 == rc) {
    CHECK(1 == r.n);
    CHECK(0 == memcmp(r.cols[0].values, &v, sizeof(T)));
    CHECK(1 == fx_next(x, r));
  }
  fx_close(x);
  return rc;
}

// Verify that a dead row's dictionary code may be anything, as its value may,
// and that a live row's code past the dictionary is an error.
// 1. For each width of a value, give a dead row a code out of range: the live
//    row comes alone.
// 2. Give the same code to a live row, and confirm the error.
// 3. Do both in a batch whose filter and sum read the column.
TEST_CASE("fx: a dictionary code of a dead row") {
  // 1.
  CHECK(0 == run_bad_code<uint8_t>(TY_EVAL_BOOL, 1, true));
  CHECK(0 == run_bad_code<int16_t>(TY_EVAL_I16, 42, true));
  CHECK(0 == run_bad_code<int32_t>(TY_EVAL_I32, 42, true));
  CHECK(0 == run_bad_code<int64_t>(TY_EVAL_I64, 42, true));
  CHECK(0 == run_bad_code<ty_int128_t>(TY_EVAL_D128, 42, true));

  // 2.
  CHECK(-1 == run_bad_code<uint8_t>(TY_EVAL_BOOL, 1, false));
  CHECK(FX_ERR_INVALID == fx_errnum());
  CHECK(-1 == run_bad_code<int16_t>(TY_EVAL_I16, 42, false));
  CHECK(-1 == run_bad_code<int32_t>(TY_EVAL_I32, 42, false));
  CHECK(-1 == run_bad_code<int64_t>(TY_EVAL_I64, 42, false));
  CHECK(-1 == run_bad_code<ty_int128_t>(TY_EVAL_D128, 42, false));

  // 3.
  for (uint8_t dead : {TY_VEC_NOTVALID, 0}) {
    fx_plan_t plan =
        agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR}, {FX_AGG_SUM, 0}});
    plan.filter = LT_20000;
    plan.filter_cols = {0};
    mem_source_t s;
    s.batches.push_back(
        batch_of({dict_of<int32_t>({5, 7}, {0, 65535, 1})}, {0, dead, 0}));
    fx_exec_t *x;
    fx_result_t r;
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    if (dead) {
      REQUIRE(0 == fx_next(x, r));
      CHECK(2 == result_at<int64_t>(r.cols[0], 0));
      CHECK(12 == result_at<int64_t>(r.cols[1], 0));
    } else {
      CHECK(-1 == fx_next(x, r));
      CHECK(FX_ERR_INVALID == fx_errnum());
    }
    fx_close(x);
  }
}

// Verify a row that fails in the filter fails the statement, and a dead
// row that would fail does not.
// 1. Filter "x / y > 0" on a batch where row 1 divides by zero.
// 2. Confirm the error is ty's DIVZERO, with the row.
// 3. Run it again with row 1 dead, and confirm the count.
TEST_CASE("fx: a failing row") {
  fx_plan_t plan = agg_plan({TY_EVAL_I32, TY_EVAL_I32}, {{FX_AGG_COUNT_STAR}});
  plan.filter =
      "(fn [x:i32.v y:i32.v] (cmp.gt.i32.vv (div.i32.vv x y) (splat.i32 0)))";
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
//    type, return a scalar, mix aggregates with columns, give nothing, or sum
//    an int8.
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
  wrong.filter = "(fn [x:i64.v] (cmp.lt.i64.vv x (splat.i64 1)))";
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
  bad.push_back({agg_plan({TY_EVAL_I32}, {}), FX_ERR_INVALID});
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

// Verify that a source that fails and sets no error is FX_ERR_SOURCE, also
// after an older error of the thread.
// 1. Leave an error: refuse a plan with no column.
// 2. Run a plan whose source returns -1 and sets nothing.
TEST_CASE("fx: a silent source failure hides no older error") {
  // 1.
  fx_plan_t none;
  CHECK(-1 == fx_plan_check(none));
  CHECK(FX_ERR_INVALID == fx_errnum());

  // 2.
  mem_source_t s;
  fx_source_t src = mem_src(s);
  src.next = [](void *, uint32_t, fx_batch_t &) { return -1; };
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR}}), src, x));
  CHECK(-1 == fx_next(x, r));
  CHECK(FX_ERR_SOURCE == fx_errnum());
  CHECK(std::string("the source failed") == fx_errmsg());
  fx_close(x);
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
                " (cmp.gt.i32.vv (div.i32.vv x (splat.i32 0)) (splat.i32 0))))";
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

// Verify min and max of a float give back the bits of the value they pick,
// a signaling NaN's too (dg issue 32): a float widened to a double and
// narrowed again would come out quiet.
// 1. Aggregate 1.0, a signaling NaN (7f800001) and 2.0, of a float.
// 2. Confirm min is 1.0 and max has the bits of the NaN, as the NaN is
//    above every number.
// 3. Group the same rows by a key, and confirm the same bits for a group
//    that holds the NaN alone, and with a number.
TEST_CASE("fx: min and max of a float keep a signaling NaN's bits") {
  auto bits_of = [](uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
  };
  auto u32_at = [](const fx_out_col_t &c, uint32_t i) {
    uint32_t u;
    memcpy(&u, static_cast<const uint8_t *>(c.values) + i * 4, 4);
    return u;
  };
  const float snan = bits_of(0x7f800001u);
  fx_exec_t *x;
  fx_result_t r;

  // 1.
  mem_source_t s;
  s.batches.push_back(batch_of({col_of<float>({1.0f, snan, 2.0f})}));
  REQUIRE(0 ==
          fx_open(agg_plan({TY_EVAL_F32}, {{FX_AGG_MIN, 0}, {FX_AGG_MAX, 0}}),
                  mem_src(s), x));
  REQUIRE(0 == fx_next(x, r));

  // 2.
  CHECK(1.0f == result_at<float>(r.cols[0], 0));
  CHECK(0x7f800001u == u32_at(r.cols[1], 0));
  fx_close(x);

  // 3.
  mem_source_t s2;
  s2.batches.push_back(batch_of(
      {col_of<int32_t>({1, 2, 2}), col_of<float>({snan, 1.0f, snan})}));
  fx_plan_t plan =
      agg_plan({TY_EVAL_I32, TY_EVAL_F32}, {{FX_AGG_MIN, 1}, {FX_AGG_MAX, 1}});
  plan.group_cols = {0};
  REQUIRE(0 == fx_open(plan, mem_src(s2), x));
  REQUIRE(0 == fx_next(x, r));
  REQUIRE(2 == r.n);
  for (uint32_t i = 0; i < r.n; ++i) {
    const int32_t key = result_at<int32_t>(r.cols[0], i);
    // Group 1 holds the NaN alone: min and max are both its bits. Group 2
    // holds 1.0 and the NaN: min is 1.0, max the NaN.
    if (1 == key) {
      CHECK(0x7f800001u == u32_at(r.cols[1], i));
      CHECK(0x7f800001u == u32_at(r.cols[2], i));
    } else {
      CHECK(1.0f == result_at<float>(r.cols[1], i));
      CHECK(0x7f800001u == u32_at(r.cols[2], i));
    }
  }
  fx_close(x);
}

/* One group of the reference model: the key, and what each aggregate holds. */
struct ref_group_t {
  bool knull;
  int32_t key;
  int64_t count_star = 0, count_v = 0, sum = 0;
  int32_t vmin = 0, vmax = 0;
};

/* The reference: the groups of the rows (key, v) that are live and pass v <
 * limit if limit is not INT32_MIN, in the order the keys first appear. */
static std::vector<ref_group_t> ref_groups(const std::vector<int32_t> &key,
                                           const std::vector<uint8_t> &key_null,
                                           const std::vector<int32_t> &v,
                                           const std::vector<uint8_t> &v_null,
                                           const std::vector<uint8_t> &dead,
                                           int32_t limit) {
  std::vector<ref_group_t> out;
  for (size_t r = 0; r < key.size(); ++r) {
    if (dead[r])
      continue;
    if (limit != INT32_MIN && (v_null[r] || v[r] >= limit))
      continue;
    size_t g = 0;
    while (g < out.size() && !(out[g].knull == key_null[r] &&
                               (key_null[r] || out[g].key == key[r])))
      ++g;
    if (g == out.size())
      out.push_back({static_cast<bool>(key_null[r]), key[r]});
    ref_group_t &q = out[g];
    ++q.count_star;
    if (v_null[r])
      continue;
    if (0 == q.count_v || v[r] < q.vmin)
      q.vmin = v[r];
    if (0 == q.count_v || v[r] > q.vmax)
      q.vmax = v[r];
    ++q.count_v;
    q.sum += v[r];
  }
  return out;
}

/* The value of row i of a result column as a double, or nothing for a null. */
static std::optional<double> val_at(const fx_out_col_t &c, uint32_t i) {
  if (c.flags[i] & TY_VEC_NULL)
    return std::nullopt;
  switch (c.type) {
  case TY_EVAL_I16:
    return result_at<int16_t>(c, i);
  case TY_EVAL_I32:
    return result_at<int32_t>(c, i);
  case TY_EVAL_I64:
    return static_cast<double>(result_at<int64_t>(c, i));
  case TY_EVAL_F32:
    return result_at<float>(c, i);
  case TY_EVAL_F64:
    return result_at<double>(c, i);
  case TY_EVAL_BOOL:
    return result_at<uint8_t>(c, i);
  case TY_EVAL_D64:
    return static_cast<double>(result_at<int64_t>(c, i));
  case TY_EVAL_D128:
    return static_cast<double>(result_at<ty_int128_t>(c, i));
  }
  return std::nullopt;
}

/* Every row of an execution, a row a vector of values (a null is nothing). */
using rows_t = std::vector<std::vector<std::optional<double>>>;

/* Read all the result batches of x into rows, and return the number of
 * batches, or -1 if one failed. */
static int collect(fx_exec_t *x, rows_t &rows) {
  fx_result_t r;
  int rc, batches = 0;
  while (0 == (rc = fx_next(x, r))) {
    ++batches;
    for (uint32_t i = 0; i < r.n; ++i) {
      rows.emplace_back();
      for (const fx_out_col_t &c : r.cols)
        rows.back().push_back(val_at(c, i));
    }
  }
  return 1 == rc ? batches : -1;
}

/* The row of rows whose first nk values are key, or nullptr. A group
 * is in a result once, in no order of its own. */
static const std::vector<std::optional<double>> *
find_group(const rows_t &rows, const std::vector<std::optional<double>> &key) {
  const std::vector<std::optional<double>> *found = nullptr;
  for (const auto &row : rows) {
    if (std::equal(key.begin(), key.end(), row.begin())) {
      REQUIRE(nullptr == found); // a group twice
      found = &row;
    }
  }
  return found;
}

// Verify grouped aggregation gives what a plain model of it gives: every
// group once, a null key a group of its own, nulls and dead rows out, the
// filter applied first, across batches.
// 1. Make 25,000 rows in three batches: a key of 1,500 values with nulls,
//    an int4 with nulls, and some dead rows.
// 2. Run the plan of the key, count(*), count(v), sum(v), min(v), max(v),
//    with a filter "v < 300", and with none.
// 3. Read every result batch, and compare each group with the model's.
TEST_CASE("fx: group by one key") {
  // 1.
  const uint32_t N = 25000;
  std::vector<int32_t> key(N), v(N);
  std::vector<uint8_t> key_null(N), v_null(N), dead(N);
  for (uint32_t r = 0; r < N; ++r) {
    key[r] = static_cast<int32_t>((r * 7919u) % 1500) - 700;
    key_null[r] = 0 == r % 97;
    v[r] = static_cast<int32_t>(r % 1000) - 500;
    v_null[r] = 0 == r % 13;
    dead[r] = 5 == r % 101;
  }
  for (int32_t limit : {INT32_MIN, 300}) {
    mem_source_t s;
    for (uint32_t from = 0; from < N; from += 10000) {
      const uint32_t to = std::min(N, from + 10000);
      std::vector<int32_t> k(key.begin() + from, key.begin() + to),
          vv(v.begin() + from, v.begin() + to);
      std::vector<uint32_t> kn, vn;
      std::vector<uint8_t> d(to - from);
      for (uint32_t r = from; r < to; ++r) {
        if (key_null[r])
          kn.push_back(r - from);
        if (v_null[r])
          vn.push_back(r - from);
        d[r - from] = dead[r];
      }
      s.batches.push_back(batch_of({col_of(k, kn), col_of(vv, vn)}, d));
    }

    // 2.
    fx_plan_t plan =
        agg_plan({TY_EVAL_I32, TY_EVAL_I32}, {{FX_AGG_COUNT_STAR, -1},
                                              {FX_AGG_COUNT, 1},
                                              {FX_AGG_SUM, 1},
                                              {FX_AGG_MIN, 1},
                                              {FX_AGG_MAX, 1}});
    plan.group_cols = {0};
    if (limit != INT32_MIN) {
      plan.filter = "(fn [v:i32.v] (cmp.lt.i32.vv v (splat.i32 300)))";
      plan.filter_cols = {1};
    }
    fx_exec_t *x;
    REQUIRE(0 == fx_open(plan, mem_src(s), x));

    // 3.
    const std::vector<ref_group_t> ref =
        ref_groups(key, key_null, v, v_null, dead, limit);
    rows_t rows;
    CHECK(collect(x, rows) >= 1);
    CHECK(ref.size() == rows.size());
    CHECK(ref.size() > 1000);
    for (const ref_group_t &q : ref) {
      std::vector<std::optional<double>> k = {
          q.knull ? std::nullopt : std::optional<double>(q.key)};
      const auto *row = find_group(rows, k);
      REQUIRE(nullptr != row);
      CHECK(q.count_star == (*row)[1]);
      CHECK(q.count_v == (*row)[2]);
      if (0 == q.count_v) {
        CHECK_FALSE((*row)[3].has_value());
        CHECK_FALSE((*row)[4].has_value());
        CHECK_FALSE((*row)[5].has_value());
      } else {
        CHECK(q.sum == (*row)[3]);
        CHECK(q.vmin == (*row)[4]);
        CHECK(q.vmax == (*row)[5]);
      }
    }
    fx_close(x);
  }
}

// Verify keys of two types, a dictionary key, and keys alone.
// 1. Group an int2 and a bool, with min and max of a double: the groups
//    are the pairs, each null in a key its own group.
// 2. Group a dictionary column of int8, with count(*).
// 3. Give keys alone: each distinct key once.
TEST_CASE("fx: two keys, a dictionary key, keys alone") {
  fx_exec_t *x;
  const std::optional<double> nul;

  // 1.
  mem_source_t s;
  s.batches.push_back(
      batch_of({col_of<int16_t>({1, 1, 2, 1, 2, 1}, {5}),
                col_of<uint8_t>({0, 1, 0, 1, 0, 0}, {4}),
                col_of<double>({3.0, 4.0, 5.0, 2.0, 7.0, 1.0})}));
  fx_plan_t plan = agg_plan({TY_EVAL_I16, TY_EVAL_BOOL, TY_EVAL_F64},
                            {{FX_AGG_MIN, 2}, {FX_AGG_MAX, 2}});
  plan.group_cols = {0, 1};
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  rows_t rows;
  CHECK(1 == collect(x, rows));
  fx_close(x);
  // The groups: (1,f) (1,t) (2,f) (2,null) (null,f).
  REQUIRE(5 == rows.size());
  auto g = [&](std::optional<double> a, std::optional<double> b) {
    const auto *row = find_group(rows, {a, b});
    REQUIRE(nullptr != row);
    return row;
  };
  CHECK(3.0 == (*g(1, 0))[2]);
  CHECK(3.0 == (*g(1, 0))[3]);
  CHECK(2.0 == (*g(1, 1))[2]);
  CHECK(4.0 == (*g(1, 1))[3]);
  CHECK(5.0 == (*g(2, 0))[2]);
  CHECK(7.0 == (*g(2, nul))[2]);
  CHECK(1.0 == (*g(nul, 0))[3]);

  // 2.
  mem_source_t s2;
  s2.batches.push_back(
      batch_of({dict_of<int64_t>({100, 200, 300}, {2, 0, 2, 2, 1, 0, 2})}));
  plan = agg_plan({TY_EVAL_I64}, {{FX_AGG_COUNT_STAR, -1}});
  plan.group_cols = {0};
  REQUIRE(0 == fx_open(plan, mem_src(s2), x));
  rows.clear();
  CHECK(1 == collect(x, rows));
  fx_close(x);
  REQUIRE(3 == rows.size());
  CHECK(4 == (*find_group(rows, {300}))[1]);
  CHECK(2 == (*find_group(rows, {100}))[1]);
  CHECK(1 == (*find_group(rows, {200}))[1]);

  // 3.
  mem_source_t s3;
  s3.batches.push_back(batch_of({col_of<int32_t>({4, 4, 9, 4, 9, 1})}));
  plan = agg_plan({TY_EVAL_I32}, {});
  plan.group_cols = {0};
  REQUIRE(0 == fx_open(plan, mem_src(s3), x));
  rows.clear();
  CHECK(1 == collect(x, rows));
  fx_close(x);
  REQUIRE(3 == rows.size());
  CHECK(1 == rows[0].size());
  CHECK(nullptr != find_group(rows, {4}));
  CHECK(nullptr != find_group(rows, {9}));
  CHECK(nullptr != find_group(rows, {1}));
}

// Verify bool keys group by value: false, true and null, whatever the byte
// under a null or a dead row, from a flat column, a dictionary or a calc
// (ISSUE.md 7.14).
// 1. Make three batches of a bool and an int4: flat with nulls and a dead
//    row over odd bytes, a dictionary with a null, and flat with no flags.
// 2. Group by the bool: three groups, with the count and the sum of each,
//    and the bytes 0 and 1 for false and true.
// 3. Group by the calc x < 5: the groups are those of the same test done by
//    hand, and its bytes are 0 and 1 too.
TEST_CASE("fx: bool keys") {
  // 1.
  auto make = [] {
    mem_source_t s;
    s.batches.push_back(
        batch_of({col_of<uint8_t>({0, 1, 1, 0, 1, 90, 77}, {3, 4, 5}),
                  col_of<int32_t>({1, 2, 3, 4, 5, 6, 7})},
                 {0, 0, 0, 0, 0, 0, TY_VEC_NOTVALID}));
    mem_col_t dict = dict_of<uint8_t>({1, 0}, {0, 1, 1, 0});
    dict.flags = {0, 0, TY_VEC_NULL, 0};
    s.batches.push_back(batch_of({dict, col_of<int32_t>({10, 20, 30, 40})}));
    s.batches.push_back(
        batch_of({col_of<uint8_t>({1, 0}), col_of<int32_t>({100, 200})}));
    return s;
  };
  const std::optional<double> nul;
  fx_plan_t plan = agg_plan({TY_EVAL_BOOL, TY_EVAL_I32},
                            {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_SUM, 1}});
  plan.calcs = {{"(fn [x:i32.v] (cmp.lt.i32.vv x (splat.i32 5)))", {1}}};
  fx_exec_t *x;

  // 2.
  plan.group_cols = {0};
  mem_source_t s = make();
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  rows_t rows;
  CHECK(1 == collect(x, rows));
  fx_close(x);
  CHECK(3 == rows.size());
  auto check = [&](std::optional<double> key, double count, double sum) {
    const auto *row = find_group(rows, {key});
    REQUIRE(nullptr != row);
    CHECK(count == (*row)[1]);
    CHECK(sum == (*row)[2]);
  };
  check(0, 3, 1 + 20 + 200);
  check(1, 5, 2 + 3 + 10 + 40 + 100);
  check(nul, 4, 4 + 5 + 6 + 30);

  // 3.
  plan.group_cols = {2};
  mem_source_t s2 = make();
  REQUIRE(0 == fx_open(plan, mem_src(s2), x));
  rows.clear();
  CHECK(1 == collect(x, rows));
  fx_close(x);
  CHECK(2 == rows.size());
  check(1, 4, 1 + 2 + 3 + 4);
  check(0, 8, 5 + 6 + 10 + 20 + 30 + 40 + 100 + 200);
}

// Verify many groups come out in batches, and that a key that is the same
// across batches is one group.
// 1. Make three batches of 10,000 rows: 25,000 distinct keys, and then the
//    first 5,000 again, with a sum of the row's number.
// 2. Count the result batches and rows, and check each group's sum.
TEST_CASE("fx: more groups than a batch") {
  // 1.
  mem_source_t s;
  for (int b = 0; b < 3; ++b) {
    std::vector<int32_t> k(10000), v(10000);
    for (int i = 0; i < 10000; ++i) {
      const int row = b * 10000 + i;
      k[i] = row < 25000 ? row : row - 25000;
      v[i] = row;
    }
    s.batches.push_back(batch_of({col_of(k), col_of(v)}));
  }
  fx_plan_t plan = agg_plan({TY_EVAL_I32, TY_EVAL_I32},
                            {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_SUM, 1}});
  plan.group_cols = {0};
  fx_exec_t *x;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));

  // 2.
  fx_result_t r;
  int batches = 0, rc;
  uint32_t rows = 0;
  std::vector<uint8_t> seen(25000, 0);
  while (0 == (rc = fx_next(x, r))) {
    ++batches;
    for (uint32_t i = 0; i < r.n; ++i, ++rows) {
      const int32_t k = result_at<int32_t>(r.cols[0], i);
      REQUIRE((k >= 0 && k < 25000));
      CHECK(0 == seen[k]);
      seen[k] = 1;
      const bool twice = k < 5000;
      CHECK((twice ? 2 : 1) == result_at<int64_t>(r.cols[1], i));
      CHECK((twice ? 2 * k + 25000 : k) == result_at<int64_t>(r.cols[2], i));
    }
  }
  CHECK(1 == rc);
  CHECK(3 == batches);
  CHECK(25000 == rows);
  fx_close(x);
}

// Verify no row gives no group, and that the memory limit stops a plan.
// 1. Group rows that are all dead, and rows the filter drops: no group.
// 2. Group 5,000 distinct keys with a limit of 1,000 bytes: FX_ERR_LIMIT.
// 3. Confirm a source that was not at its end is still closed.
TEST_CASE("fx: no group, and the memory limit") {
  fx_exec_t *x;
  fx_result_t r;

  // 1.
  mem_source_t s;
  s.batches.push_back(batch_of({col_of<int32_t>({1, 2, 3})}, {1, 1, 1}));
  fx_plan_t plan = agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR, -1}});
  plan.group_cols = {0};
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  CHECK(1 == fx_next(x, r));
  fx_close(x);

  mem_source_t s1;
  s1.batches.push_back(batch_of({col_of<int32_t>({1, 2, 3})}));
  plan.filter = "(fn [k:i32.v] (cmp.lt.i32.vv k (splat.i32 0)))";
  plan.filter_cols = {0};
  REQUIRE(0 == fx_open(plan, mem_src(s1), x));
  CHECK(1 == fx_next(x, r));
  fx_close(x);

  // 2.
  std::vector<int32_t> k(5000);
  for (int i = 0; i < 5000; ++i)
    k[i] = i;
  mem_source_t s2;
  s2.batches.push_back(batch_of({col_of(k)}));
  s2.batches.push_back(batch_of({col_of(k)}));
  plan = agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR, -1}});
  plan.group_cols = {0};
  plan.memory_limit = 1000;
  REQUIRE(0 == fx_open(plan, mem_src(s2), x));
  CHECK(-1 == fx_next(x, r));
  CHECK(FX_ERR_LIMIT == fx_errnum());
  CHECK(-1 == fx_next(x, r));

  // 3.
  fx_close(x);
  CHECK(1 == s2.closed);
}

// Verify a plan with keys that is not valid or not supported says so.
// 1. Key on a float: FX_ERR_UNSUPPORTED.
// 2. Key on a missing column: FX_ERR_INVALID.
// 3. Keys and columns to give together: FX_ERR_INVALID.
// 4. The result types are the keys' then the aggregates'.
TEST_CASE("fx: bad group plans, and their types") {
  fx_exec_t *x;
  mem_source_t s;
  fx_plan_t plan = agg_plan({TY_EVAL_F64, TY_EVAL_I32}, {{FX_AGG_COUNT, 1}});

  // A plan with keys and no memory is refused before its first batch.
  plan.group_cols = {1};
  plan.memory_limit = 0;
  CHECK(-1 == fx_open(plan, mem_src(s), x));
  CHECK(FX_ERR_INVALID == fx_errnum());
  plan.memory_limit = 1 << 20;

  // 1.
  plan.group_cols = {0};
  CHECK(-1 == fx_open(plan, mem_src(s), x));
  CHECK(FX_ERR_UNSUPPORTED == fx_errnum());

  // 2.
  plan.group_cols = {2};
  CHECK(-1 == fx_open(plan, mem_src(s), x));
  CHECK(FX_ERR_INVALID == fx_errnum());

  // 3.
  plan.group_cols = {1};
  plan.out_cols = {0};
  CHECK(-1 == fx_open(plan, mem_src(s), x));
  CHECK(FX_ERR_INVALID == fx_errnum());

  // 4.
  plan.out_cols.clear();
  plan.aggs = {{FX_AGG_MAX, 0}, {FX_AGG_SUM, 1}};
  std::vector<fx_type_t> types;
  REQUIRE(0 == fx_result_types(plan, types));
  CHECK(std::vector<fx_type_t>{TY_EVAL_I32, TY_EVAL_F64, TY_EVAL_I64} == types);
}

// Verify the hash table on keys of three types against std::map, with
// many rows that repeat a key within one batch.
// 1. Make 60,000 rows in six batches of an int2, an int8 and a bool key,
//    from a small pool of values so that groups repeat; some nulls.
// 2. Run count(*) and sum of an int4 by the three keys.
// 3. Check the groups and their counts and sums against a map.
TEST_CASE("fx: three keys against a map") {
  // 1.
  const uint32_t N = 60000;
  std::vector<int16_t> k1(N);
  std::vector<int64_t> k2(N);
  std::vector<uint8_t> k3(N);
  std::vector<int32_t> v(N);
  std::vector<uint8_t> n1(N), n2(N), n3(N);
  uint64_t seed = 12345;
  auto rnd = [&]() {
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<uint32_t>(seed >> 33);
  };
  using key_t = std::tuple<int, int64_t, int>; // -1 is null for each
  std::map<key_t, std::pair<int64_t, int64_t>> ref;
  for (uint32_t r = 0; r < N; ++r) {
    n1[r] = 0 == rnd() % 50;
    n2[r] = 0 == rnd() % 50;
    n3[r] = 0 == rnd() % 50;
    k1[r] = static_cast<int16_t>(rnd() % 40 - 20);
    k2[r] = static_cast<int64_t>(rnd() % 300) * 1000000007ll - 5;
    k3[r] = rnd() % 2;
    v[r] = static_cast<int32_t>(rnd() % 2000) - 1000;
    auto &g = ref[{n1[r] ? INT16_MIN - 1 : k1[r], n2[r] ? INT64_MIN : k2[r],
                   n3[r] ? -1 : k3[r]}];
    ++g.first;
    g.second += v[r];
  }
  mem_source_t s;
  for (uint32_t from = 0; from < N; from += 10000) {
    auto sub = [&](auto &vec) {
      return std::decay_t<decltype(vec)>(vec.begin() + from,
                                         vec.begin() + from + 10000);
    };
    auto nulls = [&](const std::vector<uint8_t> &n) {
      std::vector<uint32_t> out;
      for (uint32_t i = 0; i < 10000; ++i)
        if (n[from + i])
          out.push_back(i);
      return out;
    };
    s.batches.push_back(
        batch_of({col_of(sub(k1), nulls(n1)), col_of(sub(k2), nulls(n2)),
                  col_of(sub(k3), nulls(n3)), col_of(sub(v))}));
  }

  // 2.
  fx_plan_t plan =
      agg_plan({TY_EVAL_I16, TY_EVAL_I64, TY_EVAL_BOOL, TY_EVAL_I32},
               {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_SUM, 3}});
  plan.group_cols = {0, 1, 2};
  fx_exec_t *x;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));

  // 3.
  fx_result_t r;
  int rc;
  size_t groups = 0;
  while (0 == (rc = fx_next(x, r))) {
    for (uint32_t i = 0; i < r.n; ++i, ++groups) {
      const bool a = r.cols[0].flags[i], b = r.cols[1].flags[i],
                 c = r.cols[2].flags[i];
      const key_t key{a ? INT16_MIN - 1 : result_at<int16_t>(r.cols[0], i),
                      b ? INT64_MIN : result_at<int64_t>(r.cols[1], i),
                      c ? -1 : result_at<uint8_t>(r.cols[2], i)};
      auto it = ref.find(key);
      REQUIRE(it != ref.end());
      CHECK(it->second.first == result_at<int64_t>(r.cols[3], i));
      CHECK(it->second.second == result_at<int64_t>(r.cols[4], i));
      ref.erase(it);
    }
  }
  CHECK(1 == rc);
  CHECK(ref.empty()); // each group came out once
  CHECK(groups > 1000);
  fx_close(x);
}

// Verify the memory limit stops a plan whose groups grow past it, after
// some batches have run, and that a limit large enough lets the same plan
// run.
// 1. Make 30,000 distinct keys in three batches.
// 2. Run with a limit of 600 KB, which holds the first table and some
//    rows, but not 30,000 groups.
// 3. Run with a limit that holds everything.
TEST_CASE("fx: the limit at a resize") {
  mem_source_t src[2];
  for (auto &s : src) {
    for (int b = 0; b < 3; ++b) {
      std::vector<int32_t> k(10000);
      for (int i = 0; i < 10000; ++i)
        k[i] = b * 10000 + i;
      s.batches.push_back(batch_of({col_of(k)}));
    }
  }
  fx_plan_t plan = agg_plan({TY_EVAL_I32}, {{FX_AGG_COUNT_STAR, -1}});
  plan.group_cols = {0};
  fx_exec_t *x;
  fx_result_t r;

  // 2.
  plan.memory_limit = 600 * 1024;
  REQUIRE(0 == fx_open(plan, mem_src(src[0]), x));
  CHECK(-1 == fx_next(x, r));
  CHECK(FX_ERR_LIMIT == fx_errnum());
  fx_close(x);

  // 3.
  plan.memory_limit = 64ull << 20;
  REQUIRE(0 == fx_open(plan, mem_src(src[1]), x));
  uint32_t rows = 0;
  int rc;
  while (0 == (rc = fx_next(x, r)))
    rows += r.n;
  CHECK(1 == rc);
  CHECK(30000 == rows);
  fx_close(x);
}

// Verify the counts of an execution: the rows read, those the filter dropped,
// and the rows given, for each form of a plan.
// 1. Make three batches: 6 rows of which 2 are dead, 1 is null and 1 fails
//    the filter; 2 rows, both dead; and 3 rows of which 1 fails.
// 2. Run a filter alone, an aggregate, and a GROUP BY: each reads the 7 live
//    rows and drops 3 of them, the null too.
// 3. Confirm the rows given: the 4 that pass, one, and the 3 groups.
// 4. Confirm an execution that did not run, and none, count nothing.
TEST_CASE("fx: the counts of an execution") {
  // 1.
  auto source = [] {
    mem_source_t s;
    s.batches.push_back(
        batch_of({col_of(std::vector<int32_t>{1, 30000, 2, 3, 4, 5}, {2})},
                 {0, 0, 0, TY_VEC_NOTVALID, TY_VEC_NOTVALID, 0}));
    s.batches.push_back(batch_of({col_of(std::vector<int32_t>{1, 30000})},
                                 {TY_VEC_NOTVALID, TY_VEC_NOTVALID}));
    s.batches.push_back(batch_of({col_of(std::vector<int32_t>{1, 40000, 7})}));
    return s;
  };
  for (int form = 0; form < 3; ++form) {
    INFO("form ", form);
    fx_plan_t plan;
    plan.columns = {TY_EVAL_I32};
    plan.filter = LT_20000;
    plan.filter_cols = {0};
    if (0 == form)
      plan.out_cols = {0};
    else
      plan.aggs = {{FX_AGG_COUNT_STAR, -1}};
    if (2 == form)
      plan.group_cols = {0};

    // 2.
    mem_source_t src = source();
    fx_exec_t *x;
    fx_result_t r;
    fx_stats_t st;
    REQUIRE(0 == fx_open(plan, mem_src(src), x));
    fx_exec_stats(x, st);
    CHECK(0 == st.rows_in);
    CHECK(0 == st.rows_out);
    uint64_t given = 0;
    int rc;
    while (0 == (rc = fx_next(x, r)))
      given += r.n;
    CHECK(1 == rc);
    fx_exec_stats(x, st);
    CHECK(7 == st.rows_in);
    CHECK(3 == st.rows_removed);

    // 3.
    CHECK((0 == form ? 4u : 1 == form ? 1u : 3u) == given);
    CHECK(given == st.rows_out);
    CHECK(0 == st.build_rows);
    CHECK(0 == st.spill_depth);
    fx_close(x);

    // 4.
    fx_exec_stats(nullptr, st);
    CHECK(0 == st.rows_in);
    CHECK(0 == st.rows_out);
  }
}

// Verify a host can stop a plan that has no spill, at each place fx asks it
// (ISSUE.md 7.12).
// 1. Make a plan of groups, one of an aggregate, and one whose filter drops
//    each row, so that one call of fx_next reads every batch.
// 2. Run each over ten batches: fx asks before each, and before the end.
// 3. Stop at each of those calls in turn: FX_ERR_INTERRUPTED, no call of
//    check after it, only a close is allowed, and the source closed once.
TEST_CASE("fx: a host that stops a plan with no spill") {
  // 1.
  const std::vector<fx_type_t> columns = {TY_EVAL_I32};
  fx_plan_t groups = agg_plan(columns, {{FX_AGG_COUNT_STAR, -1}});
  groups.group_cols = {0};
  const fx_plan_t total = agg_plan(columns, {{FX_AGG_SUM, 0}});
  fx_plan_t rows = agg_plan(columns, {});
  rows.out_cols = {0};
  rows.filter = "(fn [x:i32.v] (cmp.lt.i32.vv x (splat.i32 0)))";
  rows.filter_cols = {0};
  auto make = [] {
    mem_source_t s;
    for (int32_t i = 0; i < 10; ++i)
      s.batches.push_back(batch_of({col_of<int32_t>({i, i + 1, 2 * i})}));
    return s;
  };
  for (fx_plan_t plan : {groups, total, rows}) {
    for (int at = 0; at <= 11; ++at) {
      INFO("keys ", plan.group_cols.size(), ", aggregates ", plan.aggs.size(),
           ", stop at ", at);
      fake_spill_t fake;
      fake.stop_at = at;
      plan.cancel = cancel_of(fake);
      mem_source_t s = make();
      fx_exec_t *x = nullptr;
      REQUIRE(0 == fx_open(plan, mem_src(s), x));
      fx_result_t r;
      int rc;
      while (0 == (rc = fx_next(x, r))) {
      }
      if (0 == at) {
        // 2.
        CHECK(1 == rc);
        CHECK(11 == fake.checks);
      } else {
        // 3.
        CHECK(-1 == rc);
        CHECK(FX_ERR_INTERRUPTED == fx_errnum());
        CHECK(std::string("FX_ERR_INTERRUPTED") == fx_errname(fx_errnum()));
        CHECK(at == fake.checks);
        CHECK(-1 == fx_next(x, r));
        CHECK(FX_ERR_INVALID == fx_errnum());
        CHECK(at == fake.checks);
      }
      fx_close(x);
      CHECK(1 == s.closed);
    }
  }
}
