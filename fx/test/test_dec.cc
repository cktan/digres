/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_dec.cc -- decimal columns in the executor: d64 and d128 values, whose
 * scale is the caller's. Their sums are exact in 128 bits, their min and max
 * are the integers', a filter is a ty program on them, and a group's cells
 * and a spill's rows carry 16 bytes. Each result is checked against a
 * reference made in 128 bits.
 */
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "doctest.h"
#include "fake_spill.h"
#include "fx.h"
#include "fx_internal.h"
#include "mem_source.h"

namespace {

/* One aggregate's reference over the rows it sees: PostgreSQL's, in 128 bits.
 */
struct ref_t {
  int64_t star = 0, count = 0;
  ty_int128_t sum = 0, min = 0, max = 0;
  /* Add a value, or count a null row. */
  void add(bool null, ty_int128_t v) {
    star++;
    if (null)
      return;
    if (0 == count || v < min)
      min = v;
    if (0 == count || v > max)
      max = v;
    sum += v;
    count++;
  }
};

/* Rows of columns: a key, p (d64), q (d128), with nulls and dead rows. */
struct data_t {
  std::vector<int32_t> key;
  std::vector<int64_t> p;
  std::vector<ty_int128_t> q;
  std::vector<uint8_t> p_null, q_null, dead;
};

/* n deterministic rows; p has up to 15 digits, q up to 30. */
data_t make_data(uint32_t n, uint32_t keys) {
  data_t d;
  uint64_t s = 88172645463325252ull;
  auto next = [&] {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  };
  for (uint32_t r = 0; r < n; ++r) {
    d.key.push_back(static_cast<int32_t>(next() % keys));
    d.p.push_back(static_cast<int64_t>(next() % 2000000000000000ull) -
                  1000000000000000LL);
    ty_int128_t q = static_cast<ty_int128_t>(next() % 1000000000000000000ull) *
                    (next() % 1000000000000ull);
    d.q.push_back(0 == next() % 2 ? -q : q);
    d.p_null.push_back(0 == next() % 11);
    d.q_null.push_back(0 == next() % 17);
    d.dead.push_back(0 == next() % 23);
  }
  return d;
}

/* A source of the rows, in batches of 7,000. */
mem_source_t source_of(const data_t &d) {
  mem_source_t s;
  const uint32_t N = static_cast<uint32_t>(d.key.size());
  for (uint32_t from = 0; from < N; from += 7000) {
    const uint32_t to = std::min(N, from + 7000);
    std::vector<int32_t> k(d.key.begin() + from, d.key.begin() + to);
    std::vector<int64_t> p(d.p.begin() + from, d.p.begin() + to);
    std::vector<ty_int128_t> q(d.q.begin() + from, d.q.begin() + to);
    std::vector<uint32_t> pn, qn;
    std::vector<uint8_t> dead(to - from);
    for (uint32_t r = from; r < to; ++r) {
      if (d.p_null[r])
        pn.push_back(r - from);
      if (d.q_null[r])
        qn.push_back(r - from);
      dead[r - from] = d.dead[r];
    }
    mem_batch_t b;
    b.n = to - from;
    b.cols = {col_of(k), col_of(p, pn), col_of(q, qn)};
    b.dead = dead;
    s.batches.push_back(std::move(b));
  }
  return s;
}

/* The aggregates over p and q: count(*), then for each count, sum, min, max. */
std::vector<fx_agg_t> aggs_pq() {
  return {{FX_AGG_COUNT_STAR, -1}, {FX_AGG_COUNT, 1}, {FX_AGG_SUM, 1},
          {FX_AGG_MIN, 1},         {FX_AGG_MAX, 1},   {FX_AGG_COUNT, 2},
          {FX_AGG_SUM, 2},         {FX_AGG_MIN, 2},   {FX_AGG_MAX, 2}};
}

/* The 9 results of one row of an aggregate plan, as the reference has them. */
void check_row(const fx_result_t &r, uint32_t i, size_t first, const ref_t &p,
               const ref_t &q) {
  auto at = [&](size_t k) -> const fx_out_col_t & { return r.cols[first + k]; };
  CHECK(p.star == result_at<int64_t>(at(0), i));
  CHECK(p.count == result_at<int64_t>(at(1), i));
  CHECK(TY_EVAL_D128 == at(2).type);
  CHECK(TY_EVAL_D64 == at(3).type);
  CHECK(q.count == result_at<int64_t>(at(5), i));
  CHECK(TY_EVAL_D128 == at(6).type);
  CHECK(TY_EVAL_D128 == at(7).type);
  if (0 == p.count) {
    for (size_t k : {2, 3, 4})
      CHECK(TY_VEC_NULL == at(k).flags[i]);
  } else {
    CHECK(p.sum == result_at<ty_int128_t>(at(2), i));
    CHECK(p.min == result_at<int64_t>(at(3), i));
    CHECK(p.max == result_at<int64_t>(at(4), i));
    for (size_t k : {2, 3, 4})
      CHECK(0 == at(k).flags[i]);
  }
  if (0 == q.count) {
    for (size_t k : {6, 7, 8})
      CHECK(TY_VEC_NULL == at(k).flags[i]);
  } else {
    CHECK(q.sum == result_at<ty_int128_t>(at(6), i));
    CHECK(q.min == result_at<ty_int128_t>(at(7), i));
    CHECK(q.max == result_at<ty_int128_t>(at(8), i));
  }
}

/* The groups of a grouped plan, by key, each as a string of its 9 results. */
using groups_t = std::map<int32_t, std::string>;

/* Run the grouped plan to its end into out. Returns 0, or -1 with fx's error.
 */
int collect(const fx_plan_t &plan, mem_source_t &src, groups_t &out) {
  fx_exec_t *x;
  if (0 != fx_open(plan, mem_src(src), x))
    return -1;
  fx_result_t r;
  int rc;
  while (0 == (rc = fx_next(x, r))) {
    for (uint32_t i = 0; i < r.n; ++i) {
      std::string v;
      for (size_t c = 1; c < r.cols.size(); ++c) {
        const uint32_t w = fx_type_width(r.cols[c].type);
        v.push_back(static_cast<char>(r.cols[c].flags[i]));
        v.append(static_cast<const char *>(r.cols[c].values) + i * w, w);
      }
      CHECK(out.emplace(result_at<int32_t>(r.cols[0], i), v).second);
    }
  }
  fx_close(x);
  return rc < 0 ? -1 : 0;
}

} // namespace

// Verify the ungrouped aggregates of decimals are exact, over batches with
// nulls, dead rows and a filter on a decimal.
// 1. 50,000 rows of a d64 p and a d128 q in 8 batches.
// 2. count(*), count, sum, min and max of each, with no filter, equal the
//    reference made in 128 bits; a sum of d64 is a d128.
// 3. With a filter "p < 100000000000000" (a d64 compare), the same.
TEST_CASE("fx decimal: ungrouped aggregates are exact") {
  const data_t d = make_data(50000, 100);
  for (bool filtered : {false, true}) {
    ref_t p, q;
    for (size_t r = 0; r < d.key.size(); ++r) {
      if (d.dead[r] ||
          (filtered && (d.p_null[r] || d.p[r] >= 100000000000000LL)))
        continue;
      p.add(d.p_null[r], d.p[r]);
      q.add(d.q_null[r], d.q[r]);
    }
    fx_plan_t plan;
    plan.columns = {TY_EVAL_I32, TY_EVAL_D64, TY_EVAL_D128};
    plan.aggs = aggs_pq();
    if (filtered) {
      plan.filter =
          "(fn [p:d64.v] (cmp.lt.d64.vv p (splat.d64 100000000000000)))";
      plan.filter_cols = {1};
    }
    mem_source_t s = source_of(d);
    fx_exec_t *x;
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    fx_result_t r;
    REQUIRE(0 == fx_next(x, r));
    check_row(r, 0, 0, p, q);
    CHECK(1 == fx_next(x, r));
    fx_close(x);
  }
}

// Verify grouped aggregates of decimals, with a key, equal the reference;
// then the same plan past a memory limit, with a spill, gives the same bytes.
// 1. 60,000 rows of 3,000 keys.
// 2. Each group's results equal the reference made in 128 bits.
// 3. With a limit of 600 KB and a spill, the groups equal those with none,
//    and files were made.
TEST_CASE("fx decimal: groups, and groups past the limit") {
  const data_t d = make_data(60000, 3000);
  std::map<int32_t, std::pair<ref_t, ref_t>> want;
  for (size_t r = 0; r < d.key.size(); ++r) {
    if (d.dead[r])
      continue;
    auto &g = want[d.key[r]];
    g.first.add(d.p_null[r], d.p[r]);
    g.second.add(d.q_null[r], d.q[r]);
  }
  fx_plan_t plan;
  plan.columns = {TY_EVAL_I32, TY_EVAL_D64, TY_EVAL_D128};
  plan.group_cols = {0};
  plan.aggs = aggs_pq();
  // 2.
  {
    mem_source_t s = source_of(d);
    fx_exec_t *x;
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    fx_result_t r;
    size_t groups = 0;
    int rc;
    while (0 == (rc = fx_next(x, r))) {
      for (uint32_t i = 0; i < r.n; ++i, ++groups) {
        const int32_t k = result_at<int32_t>(r.cols[0], i);
        REQUIRE(want.count(k) > 0);
        check_row(r, i, 1, want[k].first, want[k].second);
      }
    }
    CHECK(rc == 1);
    CHECK(groups == want.size());
    fx_close(x);
  }
  // 3.
  groups_t whole, spilled;
  mem_source_t s0 = source_of(d);
  REQUIRE(0 == collect(plan, s0, whole));
  fake_spill_t fake;
  plan.memory_limit = 600 * 1024;
  plan.spill = spill_of(fake);
  mem_source_t s1 = source_of(d);
  const int crc = collect(plan, s1, spilled);
  const std::string why =
      std::string(fx_errname(fx_errnum())) + ": " + fx_errmsg();
  INFO(why);
  REQUIRE(0 == crc);
  CHECK(whole == spilled);
  CHECK(fake.gone.size() > 0);
  CHECK(0 == fake.live());
}

// Verify the rows of decimal columns pass a filter on a d128, in order.
// 1. 20,000 rows; give p and q where q > 0, in the filter's d128 compare.
// 2. The rows given are those of the reference, in order, with their nulls.
TEST_CASE("fx decimal: rows that pass a filter on a d128") {
  const data_t d = make_data(20000, 10);
  fx_plan_t plan;
  plan.columns = {TY_EVAL_I32, TY_EVAL_D64, TY_EVAL_D128};
  plan.filter = "(fn [q:d128.v] (cmp.gt.d128.vv q (splat.d128 0)))";
  plan.filter_cols = {2};
  plan.out_cols = {1, 2};
  std::vector<size_t> want;
  for (size_t r = 0; r < d.key.size(); ++r) {
    if (!d.dead[r] && !d.q_null[r] && d.q[r] > 0)
      want.push_back(r);
  }
  mem_source_t s = source_of(d);
  fx_exec_t *x;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  fx_result_t r;
  size_t at = 0;
  int rc;
  while (0 == (rc = fx_next(x, r))) {
    CHECK(TY_EVAL_D64 == r.cols[0].type);
    CHECK(TY_EVAL_D128 == r.cols[1].type);
    for (uint32_t i = 0; i < r.n; ++i, ++at) {
      REQUIRE(at < want.size());
      const size_t row = want[at];
      CHECK(d.q[row] == result_at<ty_int128_t>(r.cols[1], i));
      CHECK(d.p_null[row] == (0 != (r.cols[0].flags[i] & TY_VEC_NULL)));
      if (!d.p_null[row])
        CHECK(d.p[row] == result_at<int64_t>(r.cols[0], i));
    }
  }
  CHECK(1 == rc);
  CHECK(at == want.size());
  fx_close(x);
}

// Verify a d128 column read from a source whose values are not aligned to 16
// bytes, and from a dictionary, sums as it should.
// 1. A column of 6 values given 8 bytes into its buffer: sum and max.
// 2. A dictionary of 3 d128 values and 8 codes: sum and min.
// 3. The same dictionary given 8 bytes into its buffer: the same sum and min.
TEST_CASE("fx decimal: a d128 column that is skewed, and a dictionary of it") {
  fx_exec_t *x;
  fx_result_t r;
  const ty_int128_t big =
      static_cast<ty_int128_t>(10000000000000000LL) * 1000000;
  {
    mem_col_t c = col_of<ty_int128_t>({1, 2, 3, big, -5, 6});
    c.values.insert(c.values.begin(), 8, 0);
    c.skew = 8;
    mem_source_t s;
    mem_batch_t b;
    b.n = 6;
    b.cols = {c};
    s.batches.push_back(b);
    fx_plan_t plan;
    plan.columns = {TY_EVAL_D128};
    plan.aggs = {{FX_AGG_SUM, 0}, {FX_AGG_MAX, 0}};
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    REQUIRE(0 == fx_next(x, r));
    CHECK(big + 7 == result_at<ty_int128_t>(r.cols[0], 0));
    CHECK(big == result_at<ty_int128_t>(r.cols[1], 0));
    fx_close(x);
  }
  {
    mem_source_t s;
    mem_batch_t b;
    b.n = 8;
    b.cols = {dict_of<ty_int128_t>({10, big, -3}, {0, 1, 2, 2, 0, 1, 1, 0})};
    s.batches.push_back(b);
    fx_plan_t plan;
    plan.columns = {TY_EVAL_D128};
    plan.aggs = {{FX_AGG_SUM, 0}, {FX_AGG_MIN, 0}};
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    REQUIRE(0 == fx_next(x, r));
    CHECK(30 + 3 * big - 6 == result_at<ty_int128_t>(r.cols[0], 0));
    CHECK(-3 == result_at<ty_int128_t>(r.cols[1], 0));
    fx_close(x);
  }
  {
    mem_col_t c = dict_of<ty_int128_t>({10, big, -3}, {0, 1, 2, 2, 0, 1, 1, 0});
    c.values.insert(c.values.begin(), 8, 0);
    c.skew = 8;
    mem_source_t s;
    mem_batch_t b;
    b.n = 8;
    b.cols = {c};
    s.batches.push_back(b);
    fx_plan_t plan;
    plan.columns = {TY_EVAL_D128};
    plan.aggs = {{FX_AGG_SUM, 0}, {FX_AGG_MIN, 0}};
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    REQUIRE(0 == fx_next(x, r));
    CHECK(30 + 3 * big - 6 == result_at<ty_int128_t>(r.cols[0], 0));
    CHECK(-3 == result_at<ty_int128_t>(r.cols[1], 0));
    fx_close(x);
  }
}

// Verify a d128 sum fails only if its final value is past 36 digits, in any
// order of the rows and any cut into batches, grouped or not (dg issue 101).
// 1. Make lists of values whose running sums pass 36 digits, or 128 bits,
//    and whose final sums do not: of each sign.
// 2. Sum each in one group and in no group, cut into batches of several
//    sizes: the final sum comes out.
// 3. Sum lists whose final sum is past 36 digits, one of them with its low
//    128 bits within 36 digits: each fails with RANGE.
TEST_CASE("fx decimal: a d128 sum is checked at its end") {
  const ty_int128_t top = TY_DEC128_MAX_VALUE;
  using list_t = std::vector<ty_int128_t>;
  // Sum v in batches of cut rows, in one group or none, into got. Returns
  // fx_next's result.
  auto sum = [](const list_t &v, size_t cut, bool grouped, ty_int128_t &got) {
    mem_source_t s;
    for (size_t from = 0; from < v.size(); from += cut) {
      const size_t to = std::min(v.size(), from + cut);
      mem_batch_t b;
      b.n = static_cast<uint32_t>(to - from);
      b.cols = {col_of<int32_t>(std::vector<int32_t>(to - from, 7)),
                col_of<ty_int128_t>(list_t(v.begin() + from, v.begin() + to))};
      s.batches.push_back(b);
    }
    fx_plan_t plan;
    plan.columns = {TY_EVAL_I32, TY_EVAL_D128};
    if (grouped)
      plan.group_cols = {0};
    plan.aggs = {{FX_AGG_SUM, 1}};
    fx_exec_t *x = nullptr;
    fx_result_t r;
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    const int rc = fx_next(x, r);
    if (0 == rc)
      got = result_at<ty_int128_t>(r.cols[grouped ? 1 : 0], 0);
    fx_close(x);
    return rc;
  };
  // 1. Sums that end within the limit.
  list_t many(200, top), back(199, -top);
  many.insert(many.end(), back.begin(), back.end());
  list_t wide(500, top), wide_back(499, -top);
  wide.insert(wide.end(), wide_back.begin(), wide_back.end());
  list_t low;
  for (ty_int128_t v : wide)
    low.push_back(-v);
  const std::vector<std::pair<list_t, ty_int128_t>> good = {
      {{top, 1, -1}, top},
      {{top, -1, 1}, top},
      {{-top, -1, 1}, -top},
      {many, top},
      {wide, top},
      {low, -top},
      {{top, top, -top}, top}};
  // 2. Every order and cut gives the sum.
  for (const auto &[v, want] : good) {
    for (bool grouped : {false, true}) {
      for (size_t cut : {size_t(1), size_t(2), size_t(7), v.size()}) {
        ty_int128_t got = 0;
        REQUIRE(0 == sum(v, cut, grouped, got));
        CHECK(want == got);
      }
    }
  }
  // 3. Sums past the limit: 340 of top wrap to a small negative number.
  const std::vector<list_t> bad = {{top, 1},
                                   {-top, -1},
                                   list_t(340, top),
                                   list_t(340, -top),
                                   list_t(500, top)};
  for (const list_t &v : bad) {
    for (bool grouped : {false, true}) {
      for (size_t cut : {size_t(1), v.size()}) {
        ty_int128_t got = 0;
        CHECK(-1 == sum(v, cut, grouped, got));
        CHECK(TY_ERR_RANGE == fx_errty());
      }
    }
  }
}

// Verify a d128 sum past 36 digits fails with RANGE, and that a decimal is
// no key; and that the plan text reads d64 and d128.
// 1. Two values of 10^36 - 1: the sum fails in fx_next with a ty RANGE.
// 2. A plan with a d64 key is unsupported.
// 3. The text of a plan with d64 and d128 columns compiles and runs.
TEST_CASE("fx decimal: range, keys and the plan's text") {
  fx_exec_t *x;
  fx_result_t r;
  const ty_int128_t top = TY_DEC128_MAX_VALUE;
  {
    mem_source_t s;
    mem_batch_t b;
    b.n = 2;
    b.cols = {col_of<ty_int128_t>({top, top})};
    s.batches.push_back(b);
    fx_plan_t plan;
    plan.columns = {TY_EVAL_D128};
    plan.aggs = {{FX_AGG_SUM, 0}};
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    CHECK(-1 == fx_next(x, r));
    CHECK(FX_ERR_EVAL == fx_errnum());
    CHECK(TY_ERR_RANGE == fx_errty());
    fx_close(x);
  }
  {
    mem_source_t s;
    fx_plan_t plan;
    plan.columns = {TY_EVAL_D64, TY_EVAL_I32};
    plan.group_cols = {0};
    plan.aggs = {{FX_AGG_COUNT_STAR, -1}};
    CHECK(-1 == fx_open(plan, mem_src(s), x));
    CHECK(FX_ERR_UNSUPPORTED == fx_errnum());
  }
  {
    fx_plan_t plan;
    const std::string text = "(plan [p:d64 q:d128]\n"
                             "  (filter (cmp.ge.d64.vv p (splat.d64 0)))\n"
                             "  (agg (sum p) (max q)))";
    REQUIRE(0 == fx_plan_compile(text.data(), text.size(), plan));
    CHECK(TY_EVAL_D64 == plan.columns[0]);
    CHECK(TY_EVAL_D128 == plan.columns[1]);
    mem_source_t s;
    mem_batch_t b;
    b.n = 3;
    b.cols = {col_of<int64_t>({5, -7, 9}), col_of<ty_int128_t>({1, 2, 3})};
    s.batches.push_back(b);
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    REQUIRE(0 == fx_next(x, r));
    CHECK(14 == result_at<ty_int128_t>(r.cols[0], 0));
    CHECK(3 == result_at<ty_int128_t>(r.cols[1], 0));
    fx_close(x);
  }
}

// Verify a calc, a column a ty program computes, is read by aggregates,
// keys and outputs, computes for the rows that pass the filter alone, and
// makes the error of a row that is live.
// 1. sum(p * q'), where q' is a calc d64 * d64 widened to 128 bits: equal to
//    the reference over the rows that pass.
// 2. A calc whose product overflows d64 on a row the filter drops gives no
//    error; on a row that passes, FX_ERR_EVAL with TY_ERR_RANGE.
// 3. A calc of a calc, as an output, and a plan's text with a calc.
TEST_CASE("fx calc: a column a program computes") {
  const data_t d = make_data(30000, 50);
  fx_exec_t *x;
  fx_result_t r;
  {
    fx_plan_t plan;
    plan.columns = {TY_EVAL_I32, TY_EVAL_D64, TY_EVAL_D128};
    plan.calcs = {{"(fn [a:d64.v b:d64.v] (widemul.d64.vv a b))", {1, 1}}};
    plan.filter = "(fn [k:i32.v] (cmp.lt.i32.vv k (splat.i32 25)))";
    plan.filter_cols = {0};
    plan.group_cols = {0};
    plan.aggs = {{FX_AGG_SUM, 3}, {FX_AGG_COUNT, 3}};
    std::map<int32_t, std::pair<ty_int128_t, int64_t>> want;
    for (size_t i = 0; i < d.key.size(); ++i) {
      if (d.dead[i] || d.key[i] >= 25 || d.p_null[i])
        continue;
      want[d.key[i]].first += static_cast<ty_int128_t>(d.p[i]) * d.p[i];
      want[d.key[i]].second++;
    }
    mem_source_t s = source_of(d);
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    size_t groups = 0;
    int rc;
    while (0 == (rc = fx_next(x, r))) {
      for (uint32_t i = 0; i < r.n; ++i, ++groups) {
        const int32_t k = result_at<int32_t>(r.cols[0], i);
        REQUIRE(want.count(k) > 0);
        CHECK(want[k].first == result_at<ty_int128_t>(r.cols[1], i));
        CHECK(want[k].second == result_at<int64_t>(r.cols[2], i));
      }
    }
    CHECK(1 == rc);
    CHECK(groups == want.size());
    fx_close(x);
  }
  {
    // p * p of 10^9 overflows 17 digits: rows 1 and 3 are 10^9.
    mem_batch_t b;
    b.n = 4;
    b.cols = {col_of<int32_t>({0, 1, 0, 1}),
              col_of<int64_t>({5, 1000000000, 7, 1000000000})};
    fx_plan_t plan;
    plan.columns = {TY_EVAL_I32, TY_EVAL_D64};
    plan.calcs = {{"(fn [a:d64.v] (mul.d64.vv a a))", {1}}};
    plan.filter = "(fn [k:i32.v] (cmp.eq.i32.vv k (splat.i32 0)))";
    plan.filter_cols = {0};
    plan.aggs = {{FX_AGG_SUM, 2}};
    mem_source_t s;
    s.batches.push_back(b);
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    REQUIRE(0 == fx_next(x, r));
    CHECK(25 + 49 == result_at<ty_int128_t>(r.cols[0], 0));
    fx_close(x);

    plan.filter = "(fn [k:i32.v] (cmp.ge.i32.vv k (splat.i32 0)))";
    mem_source_t s2;
    s2.batches.push_back(b);
    REQUIRE(0 == fx_open(plan, mem_src(s2), x));
    CHECK(-1 == fx_next(x, r));
    CHECK(FX_ERR_EVAL == fx_errnum());
    CHECK(TY_ERR_RANGE == fx_errty());
    fx_close(x);
  }
  {
    fx_plan_t plan;
    const std::string text = "(plan [k:i32 p:d64]\n"
                             "  (calc sq (mul.d64.vv p p))\n"
                             "  (calc sq2 (add.d64.vv sq sq))\n"
                             "  (filter (cmp.gt.i32.vv k (splat.i32 0)))\n"
                             "  (out sq2 k))";
    REQUIRE(0 == fx_plan_compile(text.data(), text.size(), plan));
    CHECK(2 == plan.calcs.size());
    mem_batch_t b;
    b.n = 3;
    b.cols = {col_of<int32_t>({1, 0, 2}), col_of<int64_t>({3, 4, -5})};
    mem_source_t s;
    s.batches.push_back(b);
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    REQUIRE(0 == fx_next(x, r));
    REQUIRE(2 == r.n);
    CHECK(TY_EVAL_D64 == r.cols[0].type);
    CHECK(18 == result_at<int64_t>(r.cols[0], 0));
    CHECK(50 == result_at<int64_t>(r.cols[0], 1));
    CHECK(2 == result_at<int32_t>(r.cols[1], 1));
    fx_close(x);
    const std::string bad = "(plan [k:i32] (calc k (add.i32.vv k k)) (out k))";
    CHECK(-1 == fx_plan_compile(bad.data(), bad.size(), plan));
    const std::string late =
        "(plan [k:i32] (calc c (add.i32.vv k k)) (filter (cmp.gt.i32.vv c "
        "(splat.i32 0))) (out k))";
    // The filter runs before the calcs: it reads the source alone.
    CHECK(-1 == fx_plan_compile(late.data(), late.size(), plan));
  }
}

// Verify that a calc may read no column: a constant, the same in each row,
// which counts for the rows that are live alone (ISSUE 1.89).
// 1. Aggregates of a constant, with a filter, over a batch with a dead row
//    and a row the filter drops, and a batch where no row passes.
// 2. The same with a key.
// 3. The constant as an output.
// 4. A null constant: a count of 0, and a null sum.
// 5. A constant that fails: an error if a row is live, and none if not.
TEST_CASE("fx calc: a constant reads no column") {
  mem_batch_t one, two;
  one.n = 5;
  one.cols = {col_of<int32_t>({1, 2, 1, 9, 2})};
  one.dead = {0, 0, TY_VEC_NOTVALID, 0, 0};
  two.n = 2;
  two.cols = {col_of<int32_t>({9, 9})};
  // Open the plan of a text on the two batches.
  auto open = [&](const std::string &text, mem_source_t &s) {
    s.batches = {one, two};
    fx_plan_t plan;
    fx_exec_t *x = nullptr;
    REQUIRE(0 == fx_plan_compile(text.data(), text.size(), plan));
    REQUIRE(0 == fx_open(plan, mem_src(s), x));
    return x;
  };
  const std::string head = "(plan [k:i32] (calc c (splat.d64 15))"
                           " (filter (cmp.lt.i32.vs k 9)) ";
  fx_result_t r;
  {
    // 1.
    mem_source_t s;
    fx_exec_t *x = open(head + "(agg (sum c) (count c) (min c) (max c)))", s);
    REQUIRE(0 == fx_next(x, r));
    CHECK(45 == result_at<ty_int128_t>(r.cols[0], 0));
    CHECK(3 == result_at<int64_t>(r.cols[1], 0));
    CHECK(15 == result_at<int64_t>(r.cols[2], 0));
    CHECK(15 == result_at<int64_t>(r.cols[3], 0));
    fx_close(x);
  }
  {
    // 2.
    mem_source_t s;
    fx_exec_t *x = open(head + "(group [k] (sum c) (count c)))", s);
    REQUIRE(0 == fx_next(x, r));
    REQUIRE(2 == r.n);
    for (uint32_t i = 0; i < 2; ++i) {
      const int64_t rows = 1 == result_at<int32_t>(r.cols[0], i) ? 1 : 2;
      CHECK(15 * rows == result_at<ty_int128_t>(r.cols[1], i));
      CHECK(rows == result_at<int64_t>(r.cols[2], i));
    }
    fx_close(x);
  }
  {
    // 3.
    mem_source_t s;
    fx_exec_t *x = open(head + "(out c k))", s);
    REQUIRE(0 == fx_next(x, r));
    REQUIRE(3 == r.n);
    for (uint32_t i = 0; i < 3; ++i)
      CHECK(15 == result_at<int64_t>(r.cols[0], i));
    fx_close(x);
  }
  {
    // 4.
    mem_source_t s;
    fx_exec_t *x = open(
        "(plan [k:i32] (calc c (splat.d64 nil)) (agg (count c) (sum c)))", s);
    REQUIRE(0 == fx_next(x, r));
    CHECK(0 == result_at<int64_t>(r.cols[0], 0));
    REQUIRE(nullptr != r.cols[1].flags);
    CHECK(0 != (r.cols[1].flags[0] & TY_VEC_NULL));
    fx_close(x);
  }
  // 5.
  for (int limit : {9, 0}) {
    mem_source_t s;
    fx_exec_t *x = open("(plan [k:i32] (calc c (splat.i32 (div.i32 1 0)))"
                        " (filter (cmp.lt.i32.vs k " +
                            std::to_string(limit) + ")) (agg (count c)))",
                        s);
    if (9 == limit) {
      CHECK(-1 == fx_next(x, r));
      CHECK(TY_ERR_DIVZERO == fx_errty());
    } else {
      REQUIRE(0 == fx_next(x, r));
      CHECK(0 == result_at<int64_t>(r.cols[0], 0));
    }
    fx_close(x);
  }
}
