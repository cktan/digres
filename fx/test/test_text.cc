/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_text.cc -- the text of a plan: what the compiler makes of it, and
 * how it says no.
 */
#include <string.h>

#include <algorithm>
#include <string>

#include "doctest.h"

#include "fx.h"
#include "mem_source.h"

/* Compile text, which must be a valid plan. */
static fx_plan_t compile_ok(const char *text) {
  fx_plan_t plan;
  REQUIRE_MESSAGE(0 == fx_plan_compile(text, strlen(text), plan), fx_errmsg());
  return plan;
}

// Verify the text of a plan compiles to the plan the struct would hold,
// and that the plan runs.
// 1. Compile an aggregate plan with a filter, with a comment in it.
// 2. Confirm its columns, its filter's text and its aggregates.
// 3. Run it over a batch and confirm the count.
TEST_CASE("fx text: an aggregate plan") {
  // 1.
  fx_plan_t plan =
      compile_ok("(plan [x:i32 z:f64]  ; the source's columns\n"
                 "  (filter (cmp.lt.i32.vv x (splat.i32 20000)))\n"
                 "  (agg (count) (count z) (sum x) (min z) (max x)))");

  // 2.
  REQUIRE(2 == plan.columns.size());
  CHECK(TY_EVAL_I32 == plan.columns[0]);
  CHECK(TY_EVAL_F64 == plan.columns[1]);
  CHECK("(fn [x:i32.v] (cmp.lt.i32.vv x (splat.i32 20000)))" == plan.filter);
  CHECK(std::vector<int32_t>{0} == plan.filter_cols);
  REQUIRE(5 == plan.aggs.size());
  CHECK(FX_AGG_COUNT_STAR == plan.aggs[0].kind);
  CHECK(FX_AGG_COUNT == plan.aggs[1].kind);
  CHECK(1 == plan.aggs[1].col);
  CHECK(FX_AGG_SUM == plan.aggs[2].kind);
  CHECK(0 == plan.aggs[2].col);
  CHECK(FX_AGG_MIN == plan.aggs[3].kind);
  CHECK(FX_AGG_MAX == plan.aggs[4].kind);
  CHECK(plan.out_cols.empty());

  // 3.
  mem_source_t s;
  mem_batch_t b;
  b.n = 4;
  b.cols = {col_of<int32_t>({5, 20000, -1, 9}),
            col_of<double>({1.5, 2.5, 3.5, 4.5})};
  s.batches.push_back(b);
  fx_exec_t *x;
  fx_result_t r;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  REQUIRE(0 == fx_next(x, r));
  CHECK(3 == result_at<int64_t>(r.cols[0], 0));
  CHECK(13 == result_at<int64_t>(r.cols[2], 0));
  CHECK(1.5 == result_at<double>(r.cols[3], 0));
  CHECK(9 == result_at<int32_t>(r.cols[4], 0));
  fx_close(x);
}

// Verify a plan of columns, and that the filter's parameters follow the
// columns' order, not the order the expression names them.
// 1. Compile an "out" plan whose filter names z before x.
// 2. Confirm the parameters are x then z, and the output order.
// 3. Compile a plan with no filter and confirm it has none.
TEST_CASE("fx text: an out plan") {
  // 1.
  fx_plan_t plan = compile_ok("(plan [x:i32 y:i64 z:i32]"
                              " (filter (cmp.lt.i32.vv z x))"
                              " (out z x))");

  // 2.
  CHECK("(fn [x:i32.v z:i32.v] (cmp.lt.i32.vv z x))" == plan.filter);
  CHECK(std::vector<int32_t>{0, 2} == plan.filter_cols);
  CHECK(std::vector<int32_t>{2, 0} == plan.out_cols);
  CHECK(plan.aggs.empty());

  // 3.
  plan = compile_ok("(plan [x:bool] (out x))");
  CHECK(plan.filter.empty());
  CHECK(plan.filter_cols.empty());
  CHECK(TY_EVAL_BOOL == plan.columns[0]);
}

// Verify the text of a plan with keys.
// 1. Compile a group plan with two keys, a filter and two aggregates.
// 2. Confirm its keys, aggregates and the filter's columns.
// 3. Compile a group plan with keys alone.
// 4. Confirm texts with an empty key list, no brackets, and a bad
//    aggregate fail with their line, column and why.
TEST_CASE("fx text: a group plan") {
  // 1.
  fx_plan_t plan = compile_ok("(plan [k:i16 b:bool v:i32]"
                              " (filter (cmp.lt.i32.vv v (splat.i32 5)))"
                              " (group [k b] (count) (sum v)))");

  // 2.
  CHECK(std::vector<int32_t>{0, 1} == plan.group_cols);
  REQUIRE(2 == plan.aggs.size());
  CHECK(FX_AGG_COUNT_STAR == plan.aggs[0].kind);
  CHECK(FX_AGG_SUM == plan.aggs[1].kind);
  CHECK(2 == plan.aggs[1].col);
  CHECK(std::vector<int32_t>{2} == plan.filter_cols);

  // 3.
  plan = compile_ok("(plan [k:i64] (group [k]))");
  CHECK(std::vector<int32_t>{0} == plan.group_cols);
  CHECK(plan.aggs.empty());

  // 4.
  const char *bad[] = {
      "(plan [k:i32] (group [] (count)))", "(plan [k:i32] (group k (count)))",
      "(plan [k:i32] (group [k] (avg k)))", "(plan [k:i32] (group [y]))"};
  const char *msg[] = {"1:15: a group is (group [key ...] aggregate ...)",
                       "1:15: a group is (group [key ...] aggregate ...)",
                       "1:27: an aggregate is count, sum, min or max",
                       "1:23: not a column of the plan"};
  for (int i = 0; i < 4; ++i) {
    fx_plan_t out;
    CHECK(-1 == fx_plan_compile(bad[i], strlen(bad[i]), out));
    CHECK(FX_ERR_INVALID == fx_errnum());
    CHECK(std::string(msg[i]) == fx_errmsg());
  }
}

// Verify the compiler says where and why a text is not a plan, and leaves
// the plan it was given alone.
// 1. Compile texts with a missing end, a bad type, an unknown column, an
//    unclosed bracket, mixed brackets and text after the plan; with a second
//    filter, an empty output list, an unknown clause, and an aggregate of two
//    columns or none (ISSUE.md 8.8).
// 2. Confirm each fails with FX_ERR_INVALID and its line, column and why.
TEST_CASE("fx text: errors") {
  struct bad_t {
    const char *text;
    const char *msg;
  };
  const bad_t bad[] = {
      {"(plan [x:i32] (filter (cmp.lt.i32.vv x (splat.i32 1))))",
       "1:1: a plan ends with (agg ...), (group ...) or (out ...)"},
      {"(plan [x:i33] (agg (count)))",
       "1:8: a column's type is i16, i32, i64, f32, f64, bool, d64 or d128"},
      {"(plan [x:i32]\n (agg (sum y)))", "2:12: not a column of the plan"},
      {"(plan [x:i32] (agg (count))", "1:1: a bracket that is never closed"},
      {"(plan [x:i32) (agg (count)))",
       "1:7: brackets of two kinds do not match"},
      {"(plan [x:i32] (agg (count))) (x", "1:30: text after the plan form"},
      {"(plan [x:i32 x:i64] (out x))", "1:14: two columns have one name"},
      {"(plan [fn:i32] (out fn))", "1:8: a column's name is not valid"},
      {"(plan [x:i32] (out x) (filter x))",
       "1:23: nothing follows agg, group or out"},
      {"(plan [x:i32] (filter (cmp.lt.i32 1 2)) (out x))",
       "1:15: the filter reads no column"},
      {"(plan [x:i32] (agg (avg x)))", "1:21: an aggregate is count, sum, min "
                                       "or max"},
      {"(plan [x:i32]\n (filter (isnull.i32.v x))\n"
       " (filter (isnull.i32.v x)) (out x))",
       "3:2: a plan has one filter"},
      {"(plan [x:i32] (out))", "1:15: an out has at least one column"},
      {"(plan [x:i32] (agg))", "1:15: an agg has at least one aggregate"},
      {"(plan [x:i32] (sort x) (out x))",
       "1:16: a clause is calc, filter, agg, group or out"},
      {"(plan [x:i32] x (out x))",
       "1:15: a clause is (calc ...), (filter ...), (agg ...), (group ...) or "
       "(out ...)"},
      {"(plan [x:i32] (agg (count) (sum x x)))",
       "1:28: this aggregate takes one column"},
      {"(plan [x:i32] (group [x] (count x x)))",
       "1:26: this aggregate takes one column"},
      {"(plan [x:i32] (agg (min)))", "1:20: this aggregate takes one column"},
      {"", "1:1: the text ends where a form should be"},
      {")", "1:1: a closing bracket with no opening one"},
  };

  // 1.
  for (const bad_t &b : bad) {
    fx_plan_t plan;
    plan.filter = "kept";
    INFO(b.text);

    // 2.
    CHECK(-1 == fx_plan_compile(b.text, strlen(b.text), plan));
    CHECK(FX_ERR_INVALID == fx_errnum());
    CHECK(std::string(b.msg) == fx_errmsg());
    CHECK("kept" == plan.filter);
  }
}

// Verify forms nested past a bound fail cleanly, and a plan fx cannot run
// is told apart from one that is malformed.
// 1. Compile a text of 100 open brackets.
// 2. Compile a sum of an int8, which is well formed but not supported.
// 3. Open a plan made without a text, whose filter ty will not read, and
//    confirm the open refuses it and closes the source.
TEST_CASE("fx text: limits and ty's part") {
  // 1.
  std::string deep(100, '(');
  fx_plan_t plan;
  CHECK(-1 == fx_plan_compile(deep.data(), deep.size(), plan));
  CHECK(FX_ERR_INVALID == fx_errnum());
  CHECK(std::string("1:66: forms nest too deep") == fx_errmsg());

  // 2.
  const char *sum = "(plan [x:i64] (agg (sum x)))";
  CHECK(-1 == fx_plan_compile(sum, strlen(sum), plan));
  CHECK(FX_ERR_UNSUPPORTED == fx_errnum());

  // 3.
  plan = compile_ok("(plan [x:i32] (agg (count)))");
  plan.filter = "(fn [x:i32.v] (nope x))";
  plan.filter_cols = {0};
  mem_source_t s;
  fx_exec_t *x = nullptr;
  CHECK(-1 == fx_open(plan, mem_src(s), x));
  CHECK(FX_ERR_INVALID == fx_errnum());
  CHECK(1 == s.closed);
}

// Verify an error in the expression of a filter or a calc fails the compile,
// at its place in the caller's text.
// 1. Compile plans with a bad operator, name, number, or type, in a filter and
//    in a calc, over some lines with blanks and comments.
// 2. Confirm each fails with its line, column and why, and leaves the plan.
TEST_CASE("fx text: an expression's error is at its place") {
  struct bad_t {
    const char *text;
    const char *msg;
  };
  const bad_t bad[] = {
      {"(plan [x:i32] (filter (nope x)) (out x))",
       "1:24: nope is not an operator"},
      {"(plan [a:i32 x:i32]\n  (filter ; the rows\n"
       "    (cmp.lt.i32.vv   x\n       (add.i32.vv x y)))\n  (out x))",
       "4:22: y is not a name"},
      {"(plan [x:i32] (filter (cmp.lt.i32.vs x 2x)) (out x))",
       "1:40: a bad number"},
      {"(plan [x:i32]\n(filter\n(cmp.lt.i32.vs x)) (out x))",
       "3:1: cmp.lt.i32.vs takes 2 operands"},
      {"(plan [x:i32] (filter\n y) (out x))", "2:2: y is not a name"},
      {"(plan [x:i32] (filter\n  x) (out x))",
       "2:3: the filter is not a bool vector"},
      {"(plan [x:i32] (calc c x)\n (filter (cmp.lt.i32.vs c 2)) (out x))",
       "2:25: c is not a name"},
      {"(plan [x:i32]\n (calc c (add.i32.vv x\n   (oops x)))\n (out c))",
       "3:5: oops is not an operator"},
      {"(plan [x:i32] (calc c\n 7.5) (out c))",
       "2:2: the type of 7.5 is not known here"},
      {"(plan [x:i32] (calc c\n (add.i32 1 2)) (out c))",
       "2:2: a calc is a vector"},
  };
  // 1.
  for (const bad_t &b : bad) {
    fx_plan_t plan;
    plan.filter = "kept";
    INFO(b.text);

    // 2.
    CHECK(-1 == fx_plan_compile(b.text, strlen(b.text), plan));
    CHECK(FX_ERR_INVALID == fx_errnum());
    CHECK(std::string(b.msg) == fx_errmsg());
    CHECK("kept" == plan.filter);
  }
}

// Verify the place of an error for each atom of an expression.
// 1. Take an expression over three lines, with a comment, and its atoms.
// 2. Put a name that nothing has in the place of each atom in turn, in a
//    filter and in a calc.
// 3. Confirm the error is at that atom's line and column.
TEST_CASE("fx text: each atom's place") {
  // 1.
  const std::string expr = "(and.bool.vv (cmp.ge.i32.vs  a 10) ; a's low end\n"
                           "\t(cmp.lt.i32.vv\n"
                           "  (add.i32.vs a 3)  (mul.i32.vv b a)))";
  const std::string heads[] = {"(plan [a:i32 b:i32]\n (filter ",
                               "(plan [a:i32 b:i32]\n (calc c "};
  const std::string tail = ") (out a))";
  for (const std::string &head : heads)
    compile_ok((head + expr + tail).c_str());
  auto in_atom = [](char c) { return nullptr == strchr(" \t\n();", c); };
  int atoms = 0;
  for (size_t i = 0; i < expr.size();) {
    if (';' == expr[i])
      i = expr.find('\n', i);
    if (!in_atom(expr[i])) {
      ++i;
      continue;
    }
    size_t end = i;
    while (in_atom(expr[end]))
      ++end;
    ++atoms;

    // 2.
    for (const std::string &head : heads) {
      std::string text = head + expr.substr(0, i);
      const size_t line = 1 + std::count(text.begin(), text.end(), '\n');
      const size_t col = text.size() - text.rfind('\n');
      text += "nope" + expr.substr(end) + tail;
      INFO(text);
      fx_plan_t plan;
      CHECK(-1 == fx_plan_compile(text.data(), text.size(), plan));

      // 3.
      const std::string at =
          std::to_string(line) + ":" + std::to_string(col) + ": nope is not ";
      INFO(fx_errmsg());
      CHECK(0 == std::string(fx_errmsg()).find(at));
    }
    i = end;
  }
  CHECK(11 == atoms);
}

// Verify a NUL byte in a plan's text is refused, and the reader does not
// loop on it.
// 1. Compile a plan with a NUL in a list, in the columns, and after the plan.
// 2. Confirm each fails with FX_ERR_INVALID at the NUL's line and column.
TEST_CASE("fx text: a NUL byte") {
  // 1.
  auto text = [](const char *s, size_t n) { return std::string(s, n); };
  const std::string texts[] = {
      text("(plan [x:i32] (agg (count\0 x)))", 31),
      text("(plan [x:i32\0] (agg (count)))", 29),
      text("(plan [x:i32] (agg (count)))\0 (x", 32),
      text("(plan [x:i32] (agg (count)))\0", 29),
  };
  const char *expect[] = {
      "1:26: a NUL byte in the text", "1:13: a NUL byte in the text",
      "1:29: text after the plan form", "1:29: text after the plan form"};

  // 2.
  for (size_t i = 0; i < 4; ++i) {
    fx_plan_t plan;
    INFO(i);
    CHECK(-1 == fx_plan_compile(texts[i].data(), texts[i].size(), plan));
    CHECK(FX_ERR_INVALID == fx_errnum());
    CHECK(std::string(expect[i]) == fx_errmsg());
  }
}
