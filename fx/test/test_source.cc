/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_source.cc -- an execution or a join as the source of the next
 * (fx_exec_source, fx_join_source): how long a batch is valid, the counts,
 * and one close of each, on success and on failure.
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

/*
 * A source of n rows (k i32, v i32) in batches of batch rows: k is i % keys,
 * and v is i. It has one buffer, and overwrites it at the next call and at
 * the close, so that a batch used too long gives wrong values.
 */
struct reuse_source_t {
  int n = 0, keys = 1, batch = 700;
  int fail_from = -1; /* the row at which a read fails, -1 for none */
  int at = 0;
  int closed = 0;
  std::vector<int32_t> k = {}, v = {};
};

/* Overwrite the batch given last. */
void spoil(reuse_source_t &s) {
  std::fill(s.k.begin(), s.k.end(), -1);
  std::fill(s.v.begin(), s.v.end(), -1);
}

/* The source's next: fill the one buffer again. */
int reuse_next(void *ctx, uint32_t max_n, fx_batch_t &out) {
  auto *s = static_cast<reuse_source_t *>(ctx);
  spoil(*s);
  if (s->fail_from >= 0 && s->at >= s->fail_from)
    return fx_set_error(FX_ERR_SOURCE, "the disk is gone");
  const int rows = std::min({s->n - s->at, s->batch, static_cast<int>(max_n)});
  if (0 == rows)
    return 1;
  s->k.resize(s->batch);
  s->v.resize(s->batch);
  for (int i = 0; i < rows; ++i) {
    s->k[i] = (s->at + i) % s->keys;
    s->v[i] = s->at + i;
  }
  s->at += rows;
  out.n = static_cast<uint32_t>(rows);
  out.cols[0] = {out.n, s->k.data(), nullptr, 0, nullptr};
  out.cols[1] = {out.n, s->v.data(), nullptr, 0, nullptr};
  return 0;
}

/* The source's close: count it. */
void reuse_close(void *ctx) {
  auto *s = static_cast<reuse_source_t *>(ctx);
  spoil(*s);
  ++s->closed;
}

/* The fx_source_t of a reuse source. */
fx_source_t src_of(reuse_source_t &s) { return {reuse_next, reuse_close, &s}; }

/* The plan of a text. */
fx_plan_t plan_of_text(const std::string &text) {
  fx_plan_t plan;
  REQUIRE(0 == fx_plan_compile(text.data(), text.size(), plan));
  return plan;
}

/* A plan that gives the rows of (k, v) that pass filter. */
fx_plan_t side_plan(const std::string &filter) {
  return plan_of_text("(plan [k:i32 v:i32] (filter " + filter + ") (out k v))");
}

/* The join of two sides on k, and the aggregate over its rows. */
fx_join_plan_t join_plan() {
  fx_join_plan_t p;
  p.probe_columns = p.build_columns = {TY_EVAL_I32, TY_EVAL_I32};
  p.probe_keys = p.build_keys = {0};
  return p;
}
const char *const AGG = "(plan [pk:i32 pv:i32 bk:i32 bv:i32] "
                        "(group [pk] (count) (sum bv) (max pv)))";

/* One group of the aggregate. */
struct group_t {
  int64_t count = 0, sum = 0;
  int32_t max = INT32_MIN;
  bool operator==(const group_t &) const = default;
};

/* What each stage of a chain did. */
struct chain_stats_t {
  fx_stats_t probe, build, join;
};

/*
 * Open the aggregate over the join of a filter of each source, each stage the
 * source of the next. Returns 0, or -1 with fx's error.
 */
int open_chain(reuse_source_t &probe, const fx_plan_t &probe_side,
               reuse_source_t &build, const fx_plan_t &build_side,
               const fx_join_plan_t &jp, const fx_plan_t &agg,
               chain_stats_t *stats, fx_exec_t *&out) {
  fx_exec_t *p = nullptr, *b = nullptr;
  fx_join_t *j = nullptr;
  REQUIRE(0 == fx_open(probe_side, src_of(probe), p));
  REQUIRE(0 == fx_open(build_side, src_of(build), b));
  const fx_source_t ps = fx_exec_source(p, stats ? &stats->probe : nullptr);
  const fx_source_t bs = fx_exec_source(b, stats ? &stats->build : nullptr);
  if (0 != fx_join_open(jp, bs, ps, j))
    return -1;
  return fx_open(agg, fx_join_source(j, stats ? &stats->join : nullptr), out);
}

/* Read x to its end into groups: 0, or -1 with fx's error. */
int read_groups(fx_exec_t *x, std::map<int32_t, group_t> &out) {
  fx_result_t r;
  int rc;
  while (0 == (rc = fx_next(x, r))) {
    for (uint32_t i = 0; i < r.n; ++i) {
      group_t &g = out[result_at<int32_t>(r.cols[0], i)];
      CHECK(0 == g.count); /* a key comes once */
      g = {result_at<int64_t>(r.cols[1], i), result_at<int64_t>(r.cols[2], i),
           result_at<int32_t>(r.cols[3], i)};
    }
  }
  return rc < 0 ? -1 : 0;
}

} // namespace

// Verify a chain of executions and a join, each the source of the next, gives
// what a plain loop gives, and that each batch lives as long as it is read.
// 1. Make a probe side of 20,000 rows and a build side of 3,000, each from a
//    source that overwrites its batch at the next call. The filters pass some
//    batches whole, whose arrays are then the source's own, some in part, and
//    some not at all.
// 2. Compute the groups of the filtered join by a loop over the keys.
// 3. Run the chain in memory, and with limits that make the join and the
//    groups spill.
// 4. Confirm the groups, that each source was closed once, by the close of
//    the last stage and not before, and that no file is left.
// 5. Confirm the counts that the close of each stage wrote.
TEST_CASE("source: a filtered join under an aggregate") {
  const int NP = 20000, NB = 3000, KEYS = 1000;
  const int P_LT = 15000, B_GE = 1000;

  // 2.
  std::map<int32_t, group_t> want;
  for (int b = B_GE; b < NB; ++b)
    for (int p = b % KEYS; p < P_LT; p += KEYS) {
      group_t &g = want[b % KEYS];
      ++g.count;
      g.sum += b;
      g.max = std::max(g.max, p);
    }

  for (bool spills : {false, true}) {
    INFO("spills ", spills);
    // 1.
    reuse_source_t probe{NP, KEYS}, build{NB, KEYS};
    fake_spill_t fake;
    fx_join_plan_t jp = join_plan();
    fx_plan_t agg = plan_of_text(AGG);
    if (spills) {
      jp.memory_limit = 20000;
      agg.memory_limit = 20000;
      jp.spill = agg.spill = spill_of(fake);
    }

    // 3.
    chain_stats_t stats;
    fx_exec_t *x = nullptr;
    REQUIRE(0 == open_chain(probe, side_plan("(cmp.lt.i32.vs v 15000)"), build,
                            side_plan("(cmp.ge.i32.vs v 1000)"), jp, agg,
                            &stats, x));
    std::map<int32_t, group_t> got;
    REQUIRE(0 == read_groups(x, got));
    fx_stats_t top;
    fx_exec_stats(x, top);
    CHECK(0 == probe.closed);
    CHECK(0 == build.closed);
    fx_close(x);

    // 4.
    CHECK(want == got);
    CHECK(1 == probe.closed);
    CHECK(1 == build.closed);
    CHECK(0 == fake.live());

    // 5.
    const uint64_t pairs = static_cast<uint64_t>(P_LT) * (NB - B_GE) / KEYS;
    CHECK(NP == stats.probe.rows_in);
    CHECK(NP - P_LT == stats.probe.rows_removed);
    CHECK(P_LT == stats.probe.rows_out);
    CHECK(NB == stats.build.rows_in);
    CHECK(NB - B_GE == stats.build.rows_out);
    CHECK(P_LT == stats.join.rows_in);
    CHECK(NB - B_GE == stats.join.build_rows);
    CHECK(pairs == stats.join.rows_out);
    CHECK(pairs == top.rows_in);
    CHECK(spills == (stats.join.spill_rows > 0));
    CHECK(spills == (top.spill_rows > 0));
  }
}

// Verify a failure at any stage of a chain reaches the host as it was made,
// and each source is closed once.
// 1. Fail a read of the probe's source, then one of the build's: confirm the
//    error's code and message, and one close of each.
// 2. Fail the program of a filter, a division by zero: confirm it is ty's
//    error with its code.
// 3. Refuse a stage as it opens: a join with a bad key, and an aggregate with
//    a bad column. Confirm the sources under it are closed.
// 4. Give a plan of another number of columns than the join's: confirm the
//    first read says so.
TEST_CASE("source: a chain that fails closes each source once") {
  const fx_plan_t all = side_plan("(cmp.ge.i32.vs v 0)");
  const fx_plan_t agg = plan_of_text(AGG);
  struct case_t {
    const char *what;
    int probe_fails, build_fails;
    fx_plan_t probe_side;
    fx_join_plan_t jp;
    fx_plan_t agg;
    bool opens;
    fx_errnum_t code;
    const char *msg; /* nullptr: not looked at */
  };
  fx_join_plan_t bad_key = join_plan();
  bad_key.probe_keys = {7};
  fx_plan_t bad_agg = agg;
  bad_agg.group_cols = {9};
  fx_plan_t narrow = plan_of_text("(plan [a:i32] (agg (count)))");
  const std::vector<case_t> cases = {
      // 1.
      {"probe read", 2100, -1, all, join_plan(), agg, true, FX_ERR_SOURCE,
       "the disk is gone"},
      {"build read", -1, 1400, all, join_plan(), agg, true, FX_ERR_SOURCE,
       "the disk is gone"},
      // 2.
      {"filter", -1, -1, side_plan("(cmp.ge.i32.vs (div.i32.vv v k) 0)"),
       join_plan(), agg, true, FX_ERR_EVAL, nullptr},
      // 3.
      {"join refused", -1, -1, all, bad_key, agg, false, FX_ERR_INVALID,
       nullptr},
      {"aggregate refused", -1, -1, all, join_plan(), bad_agg, false,
       FX_ERR_INVALID, nullptr},
      // 4.
      {"columns", -1, -1, all, join_plan(), narrow, true, FX_ERR_INVALID,
       "a plan does not fit the results it reads"},
  };
  for (const case_t &c : cases) {
    INFO("case ", c.what);
    reuse_source_t probe{5000, 100}, build{2800, 100};
    probe.fail_from = c.probe_fails;
    build.fail_from = c.build_fails;
    fx_exec_t *x = nullptr;
    const int rc =
        open_chain(probe, c.probe_side, build, all, c.jp, c.agg, nullptr, x);
    CHECK(c.opens == (0 == rc));
    if (0 == rc) {
      fx_result_t r;
      CHECK(-1 == fx_next(x, r));
    }
    CHECK(c.code == fx_errnum());
    if (nullptr != c.msg)
      CHECK(std::string(c.msg) == fx_errmsg());
    if (FX_ERR_EVAL == c.code)
      CHECK(TY_ERR_DIVZERO == fx_errty());
    fx_close(x);
    CHECK(1 == probe.closed);
    CHECK(1 == build.closed);
  }
}

// Verify a source that is closed early, or never given to fx, closes what is
// under it once, and writes its counts.
// 1. Close a source of an execution that fx was never given.
// 2. Put three executions in a chain, read one batch of the last, and close
//    it: confirm one close, and the counts of the first two so far.
TEST_CASE("source: a chain closed early") {
  const fx_plan_t all = side_plan("(cmp.ge.i32.vs v 0)");

  // 1.
  reuse_source_t s1{5000, 100};
  fx_exec_t *x = nullptr;
  REQUIRE(0 == fx_open(all, src_of(s1), x));
  fx_source_t src = fx_exec_source(x, nullptr);
  CHECK(0 == s1.closed);
  src.close(src.ctx);
  CHECK(1 == s1.closed);

  // 2.
  reuse_source_t s2{5000, 100};
  fx_stats_t first, second;
  fx_exec_t *a = nullptr, *b = nullptr, *c = nullptr;
  REQUIRE(0 == fx_open(all, src_of(s2), a));
  REQUIRE(0 == fx_open(all, fx_exec_source(a, &first), b));
  REQUIRE(0 == fx_open(all, fx_exec_source(b, &second), c));
  fx_result_t r;
  REQUIRE(0 == fx_next(c, r));
  CHECK(700 == r.n);
  CHECK(699 == result_at<int32_t>(r.cols[1], 699));
  fx_close(c);
  CHECK(1 == s2.closed);
  CHECK(700 == first.rows_in);
  CHECK(700 == second.rows_out);
}

namespace {

/* A source of two batches of an i32 and an i16 column, three rows each: the
 * first is good, and the second is good but for what spoil does to it. */
struct spoiled_t {
  void (*spoil)(fx_batch_t &) = nullptr;
  int given = 0;
  int closed = 0;
};

/* The dictionary, the values, the flags and the codes of the batches. */
const int32_t SP_A[] = {1, 2, 3};
const int16_t SP_B[] = {4, 5, 6};

/* The next batch of a spoiled source. */
int spoiled_next(void *ctx, uint32_t, fx_batch_t &b) {
  auto *s = static_cast<spoiled_t *>(ctx);
  if (2 == s->given)
    return 1;
  b.n = 3;
  b.cols[0] = ty_chunk_vec_t{3, SP_A, nullptr, 0, nullptr};
  b.cols[1] = ty_chunk_vec_t{3, SP_B, nullptr, 0, nullptr};
  if (1 == s->given++ && s->spoil)
    s->spoil(b);
  return 0;
}

/* Count a close of a spoiled source. */
void spoiled_close(void *ctx) { ++static_cast<spoiled_t *>(ctx)->closed; }

/* The fx_source_t of a spoiled source. */
fx_source_t spoiled_src(spoiled_t &s) {
  return {spoiled_next, spoiled_close, &s};
}

} // namespace

// Verify a batch that breaks the rules of a source fails the plan that reads
// it, and the join that reads it on either side, with the reason (ISSUE.md
// 8.8).
// 1. Run each reader over two good batches: it gives rows, and then the end.
// 2. Spoil the second batch in each way: no row, too many rows, a column too
//    few, a column of fewer rows or more, no values, and a dictionary with no
//    codes.
// 3. Confirm the code and the message, that a call after it is refused, and
//    that each source is closed once.
TEST_CASE("source: a batch that breaks the rules") {
  struct bad_t {
    void (*spoil)(fx_batch_t &);
    const char *msg;
  };
  const char *bad_batch = "the source gave a bad batch";
  const char *bad_col = "a batch's column does not fit";
  const bad_t bad[] = {
      {nullptr, nullptr},
      {[](fx_batch_t &b) { b.n = 0; }, bad_batch},
      {[](fx_batch_t &b) { b.n = FX_BATCH_MAX + 1; }, bad_batch},
      {[](fx_batch_t &b) { b.cols.pop_back(); }, bad_batch},
      {[](fx_batch_t &b) { b.cols[1].n = 2; }, bad_col},
      {[](fx_batch_t &b) { b.cols[1].n = 4; }, bad_col},
      {[](fx_batch_t &b) { b.cols[1].values = nullptr; }, bad_col},
      {[](fx_batch_t &b) { b.cols[1].dict_n = 3; },
       "a dictionary has no codes"},
  };
  enum reader_t { ROWS, AGGS, BUILD, PROBE };
  for (const bad_t &c : bad) {
    for (reader_t reader : {ROWS, AGGS, BUILD, PROBE}) {
      INFO("reader ", static_cast<int>(reader), ": ",
           std::string(c.msg ? c.msg : "good"));
      spoiled_t s, other;
      s.spoil = c.spoil;
      fx_exec_t *x = nullptr;
      fx_join_t *j = nullptr;
      if (ROWS == reader || AGGS == reader) {
        fx_plan_t plan;
        plan.columns = {TY_EVAL_I32, TY_EVAL_I16};
        if (ROWS == reader)
          plan.out_cols = {0, 1};
        else
          plan.aggs = {{FX_AGG_SUM, 0}, {FX_AGG_SUM, 1}};
        REQUIRE(0 == fx_open(plan, spoiled_src(s), x));
      } else {
        fx_join_plan_t plan;
        plan.probe_columns = plan.build_columns = {TY_EVAL_I32, TY_EVAL_I16};
        plan.probe_keys = plan.build_keys = {0};
        REQUIRE(0 == fx_join_open(plan,
                                  spoiled_src(BUILD == reader ? s : other),
                                  spoiled_src(BUILD == reader ? other : s), j));
      }
      const auto next = [&] {
        fx_result_t r;
        return x ? fx_next(x, r) : fx_join_next(j, r);
      };
      int rc, batches = 0;
      while (0 == (rc = next()))
        ++batches;
      if (nullptr == c.spoil) {
        // 1.
        CHECK(1 == rc);
        CHECK(batches > 0);
      } else {
        // 2. and 3.
        CHECK(-1 == rc);
        CHECK(FX_ERR_INVALID == fx_errnum());
        CHECK(std::string(c.msg) == fx_errmsg());
        CHECK(-1 == next());
        CHECK(FX_ERR_INVALID == fx_errnum());
        CHECK(std::string(c.msg) != fx_errmsg());
      }
      fx_close(x);
      fx_join_close(j);
      CHECK(1 == s.closed);
      CHECK((x ? 0 : 1) == other.closed);
    }
  }
}

// Verify a column that the plan does not use may be zero in a batch.
// 1. Spoil the second column of a batch whole, and sum the first alone.
// 2. Confirm the sum is of both batches.
TEST_CASE("source: a column the plan does not use") {
  // 1.
  spoiled_t s;
  s.spoil = [](fx_batch_t &b) { b.cols[1] = ty_chunk_vec_t{}; };
  fx_plan_t plan;
  plan.columns = {TY_EVAL_I32, TY_EVAL_I16};
  plan.aggs = {{FX_AGG_SUM, 0}};
  fx_exec_t *x = nullptr;
  fx_result_t r;
  REQUIRE(0 == fx_open(plan, spoiled_src(s), x));
  // 2.
  REQUIRE(0 == fx_next(x, r));
  CHECK(12 == result_at<int64_t>(r.cols[0], 0));
  fx_close(x);
}

// Verify that every code up to FX_ERR_LAST has its own name, which is the
// enumerator's.
// 1. Check the table below has an entry for each code, in order.
// 2. Check each code's name.
// 3. A number past the last code is "FX_ERR_UNKNOWN".
TEST_CASE("every fx error code has its name") {
#define FX_CODE(code) {code, #code}
  static const struct {
    fx_errnum_t code;
    const char *name;
  } codes[] = {
      FX_CODE(FX_OK),           FX_CODE(FX_ERR_INVALID),
      FX_CODE(FX_ERR_NOMEM),    FX_CODE(FX_ERR_UNSUPPORTED),
      FX_CODE(FX_ERR_SOURCE),   FX_CODE(FX_ERR_EVAL),
      FX_CODE(FX_ERR_LIMIT),    FX_CODE(FX_ERR_SPILL),
      FX_CODE(FX_ERR_INTERNAL), FX_CODE(FX_ERR_INTERRUPTED),
  };
#undef FX_CODE
  // 1. A new code must have an entry here.
  static_assert(sizeof(codes) / sizeof(codes[0]) == FX_ERR_LAST + 1);
  for (int i = 0; i <= FX_ERR_LAST; ++i) {
    CHECK(i == codes[i].code);
    // 2.
    CHECK(std::string(codes[i].name) == fx_errname(codes[i].code));
  }
  // 3.
  CHECK(std::string("FX_ERR_UNKNOWN") ==
        fx_errname(static_cast<fx_errnum_t>(FX_ERR_LAST + 1)));
}
