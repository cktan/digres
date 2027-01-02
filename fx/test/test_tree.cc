/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_tree.cc -- a tree of plans and joins: its text, its run against the
 * same plans and joins put together by hand, and how it says no.
 */
#include <string.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "doctest.h"
#include "fake_spill.h"
#include "fx.h"
#include "mem_source.h"

namespace {

/* Compile text, which must be a valid tree. */
fx_tree_t tree_ok(const char *text) {
  fx_tree_t tree;
  REQUIRE_MESSAGE(0 == fx_tree_compile(text, strlen(text), tree), fx_errmsg());
  return tree;
}

/* Compile text, which must be a valid plan. */
fx_plan_t plan_ok(const char *text) {
  fx_plan_t plan;
  REQUIRE_MESSAGE(0 == fx_plan_compile(text, strlen(text), plan), fx_errmsg());
  return plan;
}

/* A source of n rows of (i % keys, i % 10), two int4, 100 a batch: every
 * 13th key is null. */
mem_source_t rows_of(int n, int keys) {
  mem_source_t s;
  for (int from = 0; from < n; from += 100) {
    std::vector<int32_t> k, v;
    std::vector<uint32_t> nulls;
    for (int i = from; i < n && i < from + 100; ++i) {
      if (0 == i % 13)
        nulls.push_back(static_cast<uint32_t>(k.size()));
      k.push_back(i % keys);
      v.push_back(i % 10);
    }
    mem_batch_t b;
    b.n = static_cast<uint32_t>(k.size());
    b.cols = {col_of(k, nulls), col_of(v)};
    s.batches.push_back(b);
  }
  return s;
}

/* A group's key, its count and its sum. */
using group_t = std::vector<int64_t>;

/* Run x, of an int4 key, a count and a sum, to its end: its groups, in the
 * order of the key, and what it did. It closes x. */
std::vector<group_t> groups_of(fx_exec_t *x, fx_stats_t &stats) {
  std::vector<group_t> out;
  fx_result_t r;
  int rc;
  while (0 == (rc = fx_next(x, r))) {
    for (uint32_t i = 0; i < r.n; ++i) {
      REQUIRE(0 == r.cols[0].flags[i]);
      REQUIRE(0 == r.cols[2].flags[i]);
      out.push_back({result_at<int32_t>(r.cols[0], i),
                     result_at<int64_t>(r.cols[1], i),
                     result_at<int64_t>(r.cols[2], i)});
    }
  }
  REQUIRE_MESSAGE(1 == rc, fx_errmsg());
  fx_exec_stats(x, stats);
  fx_close(x);
  std::sort(out.begin(), out.end());
  return out;
}

/* Confirm two nodes did the same. */
void check_same(const fx_stats_t &a, const fx_stats_t &b) {
  CHECK(a.rows_in == b.rows_in);
  CHECK(a.build_rows == b.build_rows);
  CHECK(a.rows_removed == b.rows_removed);
  CHECK(a.rows_out == b.rows_out);
  CHECK(a.spill_rows == b.spill_rows);
  CHECK(a.spill_bytes == b.spill_bytes);
  CHECK(a.spill_depth == b.spill_depth);
}

} // namespace

// Verify one text runs a whole filtered join under an aggregate, and does
// what the plans and the join put together by hand do (ISSUE.md 7.10).
// 1. Make two tables, and the groups of their join by a plain loop.
// 2. Put the filter of the probe side, the join, and the aggregate together by
//    hand, each the source of the next, and run them.
// 3. Compile the one text of them all, and run it over the same tables.
// 4. Confirm the groups are the loop's, both ways, that every node did the
//    same work, and that each source was closed once.
// Steps 2 to 4 run in memory, and with a limit that makes both the join and
// the aggregate spill.
TEST_CASE("tree: a filtered join under an aggregate") {
  // 1.
  const int probe_n = 4000, build_n = 1500, keys = 700;
  std::map<int32_t, group_t> groups;
  for (int i = 0; i < probe_n; ++i) {
    for (int j = i % keys; j < build_n; j += keys) {
      if (0 == i % 13 || 0 == j % 13 || i % 10 >= 4)
        continue;
      group_t &g =
          groups.try_emplace(i % keys, group_t{i % keys, 0, 0}).first->second;
      ++g[1];
      g[2] += j % 10;
    }
  }
  std::vector<group_t> expected;
  for (const auto &g : groups)
    expected.push_back(g.second);
  REQUIRE(expected.size() > 200);

  for (const uint64_t limit : {uint64_t{64} << 20, uint64_t{8000}}) {
    INFO("limit ", limit);
    fake_spill_t fake;
    fx_tree_env_t env;
    env.memory_limit = limit;
    env.spill = spill_of(fake);

    // 2.
    fx_stats_t side1, join1, top1;
    mem_source_t p1 = rows_of(probe_n, keys), b1 = rows_of(build_n, keys);
    fx_exec_t *side = nullptr, *x = nullptr;
    REQUIRE(0 == fx_open(plan_ok("(plan [k:i32 x:i32]"
                                 " (filter (cmp.lt.i32.vs x 4)) (out k))"),
                         mem_src(p1), side));
    fx_join_plan_t join;
    join.probe_columns = {TY_EVAL_I32};
    join.build_columns = {TY_EVAL_I32, TY_EVAL_I32};
    join.probe_keys = join.build_keys = {0};
    join.memory_limit = limit / 2;
    join.spill = env.spill;
    fx_join_t *j = nullptr;
    REQUIRE(0 ==
            fx_join_open(join, mem_src(b1), fx_exec_source(side, &side1), j));
    fx_plan_t agg = plan_ok("(plan [k:i32 b_k:i32 y:i32]"
                            " (group [k] (count) (sum y)))");
    agg.memory_limit = limit / 2;
    agg.spill = env.spill;
    REQUIRE(0 == fx_open(agg, fx_join_source(j, &join1), x));
    const std::vector<group_t> by_hand = groups_of(x, top1);

    // 3.
    fx_tree_t tree = tree_ok("(plan (join inner [[k b_k]]\n"
                             "        (plan [k:i32 x:i32]\n"
                             "          (filter (cmp.lt.i32.vs x 4)) (out k))\n"
                             "        [b_k:i32 y:i32])\n"
                             "  (group [k] (count) (sum y)))");
    fx_stats_t side2, join2, top2;
    tree.kids[0].stats = &join2;
    tree.kids[0].kids[0].stats = &side2;
    mem_source_t p2 = rows_of(probe_n, keys), b2 = rows_of(build_n, keys);
    x = nullptr;
    REQUIRE_MESSAGE(0 == fx_tree_open(tree, env, {mem_src(p2), mem_src(b2)}, x),
                    fx_errmsg());
    const std::vector<group_t> by_text = groups_of(x, top2);

    // 4.
    CHECK(expected == by_hand);
    CHECK(expected == by_text);
    check_same(side1, side2);
    check_same(join1, join2);
    check_same(top1, top2);
    CHECK((8000 == limit) == (join2.spill_rows > 0));
    CHECK((8000 == limit) == (top2.spill_rows > 0));
    for (const mem_source_t *s : {&p1, &b1, &p2, &b2})
      CHECK(1 == s->closed);
    CHECK(0 == fake.live());
  }
}

// Verify what the compiler makes of each form a tree has.
// 1. Compile a plan over a source, and confirm the text of a plan is also that
//    of a tree.
// 2. Compile a join of each kind, and confirm its kind, its keys, its sides
//    and the columns the plan over it reads.
// 3. Compile a join of a join and an inner aggregate, whose results have
//    names, and run it: the rows of a whose x is the largest of their key,
//    with a row of c.
TEST_CASE("tree: the forms of a text") {
  // 1.
  const char *flat = "(plan [x:i32 y:i64] (out y))";
  fx_tree_t t = tree_ok(flat);
  CHECK(FX_TREE_PLAN == t.kind);
  CHECK(plan_ok(flat).columns == t.plan.columns);
  CHECK(plan_ok(flat).out_cols == t.plan.out_cols);
  REQUIRE(1 == t.kids.size());
  CHECK(FX_TREE_SOURCE == t.kids[0].kind);
  CHECK(t.plan.columns == t.kids[0].columns);

  // 2. A semi and an anti join have the probe side's columns alone, so the
  // build side may use their names.
  const std::pair<const char *, fx_join_kind_t> kinds[] = {
      {"inner", FX_JOIN_INNER}, {"left", FX_JOIN_LEFT},
      {"right", FX_JOIN_RIGHT}, {"full", FX_JOIN_FULL},
      {"semi", FX_JOIN_SEMI},   {"anti", FX_JOIN_ANTI}};
  for (const auto &[word, kind] : kinds) {
    INFO(word);
    const bool probe_only = FX_JOIN_SEMI == kind || FX_JOIN_ANTI == kind;
    const std::string text = std::string("(plan (join ") + word +
                             (probe_only ? " [[k k] [x l]] [x:i32 k:i64]"
                                           " [l:i32 k:i64]) (out k))"
                                         : " [[k m] [x l]] [x:i32 k:i64]"
                                           " [l:i32 m:i64]) (out m))");
    t = tree_ok(text.c_str());
    const fx_tree_t &j = t.kids[0];
    REQUIRE(FX_TREE_JOIN == j.kind);
    CHECK(kind == j.join.kind);
    CHECK(std::vector<int32_t>{1, 0} == j.join.probe_keys);
    CHECK(std::vector<int32_t>{1, 0} == j.join.build_keys);
    REQUIRE(2 == j.kids.size());
    CHECK(j.join.probe_columns == j.kids[0].columns);
    CHECK(j.join.build_columns == j.kids[1].columns);
    CHECK((probe_only ? 2 : 4) == t.plan.columns.size());
    CHECK(std::vector<int32_t>{probe_only ? 1 : 3} == t.plan.out_cols);
  }

  // 3.
  t = tree_ok("(plan (join semi [[k c]]\n"
              "        (join inner [[k g] [x top]]\n"
              "          [k:i32 x:i32]\n"
              "          (plan [g:i32 y:i32]\n"
              "            (group [g] (as top (max y)) (as n (count)))))\n"
              "        [c:i32])\n"
              "  (out k x n))");
  const std::vector<int32_t> k = {1, 1, 2, 2, 3}, x = {5, 7, 3, 3, 9};
  mem_source_t a, a_again, c;
  mem_batch_t b;
  b.n = 5;
  b.cols = {col_of(k), col_of(x)};
  a.batches.push_back(b);
  a_again.batches.push_back(b);
  b.n = 3;
  b.cols = {col_of<int32_t>({2, 3, 3})};
  c.batches.push_back(b);
  fx_exec_t *exec = nullptr;
  REQUIRE_MESSAGE(0 == fx_tree_open(t, fx_tree_env_t{},
                                    {mem_src(a), mem_src(a_again), mem_src(c)},
                                    exec),
                  fx_errmsg());
  std::vector<group_t> rows;
  fx_result_t r;
  while (0 == fx_next(exec, r)) {
    for (uint32_t i = 0; i < r.n; ++i)
      rows.push_back({result_at<int32_t>(r.cols[0], i),
                      result_at<int32_t>(r.cols[1], i),
                      result_at<int64_t>(r.cols[2], i)});
  }
  fx_close(exec);
  std::sort(rows.begin(), rows.end());
  CHECK(std::vector<group_t>{{2, 3, 2}, {2, 3, 2}, {3, 9, 1}} == rows);
}

// Verify a bad tree fails at its place in the text.
// 1. Compile texts that each have one fault of a tree.
// 2. Confirm the code, the place and the message, and that out is unchanged.
TEST_CASE("tree: errors of a text") {
  struct bad_t {
    const char *text;
    const char *msg;
    fx_errnum_t code = FX_ERR_INVALID;
  };
  const bad_t bad[] = {
      {"[x:i32]", "1:1: a plan is (plan [columns] clause ...)"},
      {"(join inner [[x y]] [x:i32] [y:i32])",
       "1:1: a plan is (plan [columns] clause ...)"},
      {"(plan (scan x) (out x))",
       "1:7: an input is [name:type ...], (plan ...) or (join ...)"},
      {"(plan x (out x))",
       "1:7: an input is [name:type ...], (plan ...) or (join ...)"},
      {"(plan (join [[x y]] [x:i32] [y:i32]) (out x))",
       "1:7: a join is (join kind [[probe-key build-key] ...] probe build)"},
      {"(plan (join outer [[x y]] [x:i32] [y:i32]) (out x))",
       "1:13: a join is inner, left, right, full, semi or anti"},
      {"(plan (join inner [x y] [x:i32] [y:i32]) (out x))",
       "1:20: a join's key is [probe-column build-column]"},
      {"(plan (join inner [[y y]] [x:i32] [y:i32]) (out x))",
       "1:21: not a column of the probe side"},
      {"(plan (join inner [[x x]] [x:i32] [y:i32]) (out x))",
       "1:23: not a column of the build side"},
      {"(plan (join inner [] [x:i32] [y:i32]) (out x))",
       "1:7: a join has no keys, or its sides have a different number of them"},
      {"(plan (join inner [[x y]] [x:i32] [y:i64]) (out x))",
       "1:7: the keys of a join have different types"},
      {"(plan (join inner [[x y]] [x:f64] [y:f64]) (out x))",
       "1:7: a join key of a float", FX_ERR_UNSUPPORTED},
      {"(plan (join inner [[x x]] [x:i32] [x:i32]) (out x))",
       "1:7: two columns of a join have one name"},
      {"(plan (plan [x:i32] (agg (count))) (out x))",
       "1:7: an aggregate of an inner plan has a name: (as name aggregate)"},
      {"(plan (plan [x:i32] (out x x)) (out x))",
       "1:7: two columns of an inner plan have one name"},
      {"(plan (plan [x:i32] (agg (as n))) (out n))",
       "1:26: a named aggregate is (as name aggregate)"},
      {"(plan (plan [x:i32] (agg (as nil (count)))) (out n))",
       "1:26: a named aggregate is (as name aggregate)"},
      {"(plan (plan [x:i32] (agg [as n (count)])) (out n))",
       "1:26: an aggregate is (count), (count c), (sum c), (min c) or "
       "(max c)"},
      {"(plan\n (plan [x:i64] (agg (as s (sum x)))) (out s))",
       "2:2: sum of this type is not supported", FX_ERR_UNSUPPORTED},
      {"(plan\n (plan [x:i32] (filter (nope x)) (out x)) (out x))", nullptr},
  };
  for (const bad_t &b : bad) {
    INFO(b.text);
    fx_tree_t tree;
    tree.columns = {TY_EVAL_BOOL};
    CHECK(-1 == fx_tree_compile(b.text, strlen(b.text), tree));
    CHECK(b.code == fx_errnum());
    if (nullptr != b.msg)
      CHECK(std::string(b.msg) == fx_errmsg());
    else // ty's message, at the expression's place
      CHECK(0 == std::string(fx_errmsg()).find("2:25: "));
    CHECK(std::vector<fx_type_t>{TY_EVAL_BOOL} == tree.columns);
    CHECK(tree.kids.empty());
  }
}

// Verify the limit and the spill of a tree are the host's, whatever its nodes
// hold: a host that builds a tree need not set them (ISSUE.md 1.136).
// 1. Make a tree of a plan with keys over a join over a plan with keys, and
//    put in each node no memory, and a spill that lacks a directory.
// 2. Open it with a good limit and no spill, and confirm its groups.
// 3. Open it with no memory, and then with that spill, and confirm it fails,
//    and that each source was closed once.
TEST_CASE("tree: the host's limit and spill replace those of a node") {
  // 1.
  fx_tree_t t = tree_ok("(plan (join inner [[k l]]\n"
                        "        (plan [k:i32 x:i32] (group [k] (as n (count))"
                        " (as s (sum x))))\n"
                        "        [l:i32 y:i32])\n"
                        "  (group [k] (count) (sum y)))");
  fx_spill_t bad;
  bad.prefix = "stale";
  fx_tree_t &join = t.kids[0];
  t.plan.memory_limit = join.join.memory_limit = 0;
  join.kids[0].plan.memory_limit = 0;
  t.plan.spill = join.join.spill = join.kids[0].plan.spill = bad;

  for (int way = 0; way < 3; ++way) {
    INFO("way ", way);
    fx_tree_env_t env;
    if (1 == way)
      env.memory_limit = 0;
    if (2 == way)
      env.spill = bad;
    mem_source_t p = rows_of(300, 7), b = rows_of(300, 7);
    fx_exec_t *x = nullptr;
    const int rc = fx_tree_open(t, env, {mem_src(p), mem_src(b)}, x);
    if (0 == way) {
      // 2. A group's count is that of its rows of the build side.
      REQUIRE_MESSAGE(0 == rc, fx_errmsg());
      std::vector<group_t> expected;
      for (int64_t k = 0; k < 7; ++k) {
        group_t g{k, 0, 0};
        for (int i = 0; i < 300; ++i) {
          if (0 != i % 13 && k == i % 7) {
            ++g[1];
            g[2] += i % 10;
          }
        }
        expected.push_back(g);
      }
      fx_stats_t stats;
      CHECK(expected == groups_of(x, stats));
    } else {
      // 3.
      CHECK(-1 == rc);
      CHECK(FX_ERR_INVALID == fx_errnum());
      CHECK(nullptr == x);
    }
    CHECK(1 == p.closed);
    CHECK(1 == b.closed);
  }
}

// Verify an open that fails closes each source once, whatever node failed.
// 1. Make a join of two inner plans under an aggregate.
// 2. Break it in one way at a time: too few sources and too many, a root that
//    is not a plan, a node with a kid missing, columns that are not those of
//    the kid, a program ty does not read on each side, and no memory.
// 3. Confirm the open fails, and that each source given was closed once.
TEST_CASE("tree: an open that fails closes every source") {
  // 1.
  const fx_tree_t good =
      tree_ok("(plan (join inner [[k l]] (plan [k:i32] (out k))\n"
              "                          (plan [l:i32] (out l)))\n"
              "  (group [k] (count)))");
  // 2.
  for (int way = 0; way < 9; ++way) {
    INFO("way ", way);
    fx_tree_t t = good;
    fx_tree_env_t env;
    size_t n = 2;
    fx_tree_t &join = t.kids[0];
    switch (way) {
    case 0:
      n = 1;
      break;
    case 1:
      n = 3;
      break;
    case 2:
      t = fx_tree_t(join);
      break;
    case 3:
      join.kids.pop_back();
      break;
    case 4:
      t.plan.columns[1] = TY_EVAL_I64;
      break;
    case 5:
      join.join.build_columns[0] = TY_EVAL_I64;
      break;
    case 6:
    case 7:
      join.kids[way - 6].plan.filter = "(fn [k:i32.v] (nope k))";
      join.kids[way - 6].plan.filter_cols = {0};
      break;
    case 8:
      env.memory_limit = 0;
      break;
    }
    mem_source_t s[3];
    std::vector<fx_source_t> sources;
    for (size_t i = 0; i < n; ++i)
      sources.push_back(mem_src(s[i]));
    fx_exec_t *x = nullptr;
    // 3.
    CHECK(-1 == fx_tree_open(t, env, sources, x));
    CHECK(FX_ERR_INVALID == fx_errnum());
    CHECK(nullptr == x);
    for (size_t i = 0; i < n; ++i)
      CHECK(1 == s[i].closed);
  }
}
