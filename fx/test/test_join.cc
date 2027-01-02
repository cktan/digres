/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_join.cc -- the hash join (JOIN_PLAN.md): each kind against a plain
 * loop over both sides, in memory and past the limit, with nulls, repeated
 * keys, empty sides, two keys, and a host that refuses or stops.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "doctest.h"
#include "fake_spill.h"
#include "fx.h"
#include "fx_group.h"
#include "fx_spill.h"
#include "mem_source.h"

namespace {

/* A deterministic stream of numbers. */
struct rng_t {
  uint64_t s;
  explicit rng_t(uint64_t seed) : s(seed) {}
  /* The next number of the stream. */
  uint64_t next() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  }
};

/* One side of a join: a key of an int4, a second key of an int2, and an
 * int8 value, with nulls in the first key and the value. */
struct data_t {
  std::vector<int32_t> k;
  std::vector<int16_t> k2;
  std::vector<int64_t> v;
  std::vector<uint32_t> knull, vnull;
};

/* n rows of nkeys distinct keys: every 53rd key and every 7th value null. */
data_t make_data(uint32_t n, uint32_t nkeys, uint64_t seed) {
  rng_t rng(seed);
  data_t d;
  for (uint32_t r = 0; r < n; ++r) {
    d.k.push_back(static_cast<int32_t>(rng.next() % nkeys));
    d.k2.push_back(static_cast<int16_t>(rng.next() % 3));
    d.v.push_back(static_cast<int64_t>(rng.next() % 100000));
    if (0 == r % 53)
      d.knull.push_back(r);
    if (0 == r % 7)
      d.vnull.push_back(r);
  }
  return d;
}

const std::vector<fx_type_t> TYPES3 = {TY_EVAL_I32, TY_EVAL_I16, TY_EVAL_I64};

/* A source of the data, in batches of batch rows. */
mem_source_t source_of(const data_t &d, uint32_t batch) {
  mem_source_t s;
  const uint32_t n = static_cast<uint32_t>(d.k.size());
  for (uint32_t from = 0; from < n; from += batch) {
    const uint32_t to = std::min(n, from + batch);
    auto cut = [&](const std::vector<uint32_t> &nulls) {
      std::vector<uint32_t> v;
      for (uint32_t r : nulls) {
        if (r >= from && r < to)
          v.push_back(r - from);
      }
      return v;
    };
    mem_batch_t b;
    b.n = to - from;
    b.cols.push_back(
        col_of(std::vector<int32_t>(d.k.begin() + from, d.k.begin() + to),
               cut(d.knull)));
    b.cols.push_back(
        col_of(std::vector<int16_t>(d.k2.begin() + from, d.k2.begin() + to)));
    b.cols.push_back(
        col_of(std::vector<int64_t>(d.v.begin() + from, d.v.begin() + to),
               cut(d.vnull)));
    s.batches.push_back(std::move(b));
  }
  return s;
}

/* The bytes of one value of a result: a flag, 0 or 1, and the value. */
void put_value(std::string &out, bool null, const void *value, uint32_t w) {
  out.push_back(null ? 1 : 0);
  if (null)
    out.append(w, '\0');
  else
    out.append(static_cast<const char *>(value), w);
}

/* Row r of the data as the bytes of a result, or all nulls if r < 0. */
std::string encode(const data_t &d, int64_t r) {
  std::string out;
  const bool none = r < 0;
  auto has = [&](const std::vector<uint32_t> &nulls) {
    return none || std::find(nulls.begin(), nulls.end(), r) != nulls.end();
  };
  const int32_t k = none ? 0 : d.k[r];
  const int16_t k2 = none ? 0 : d.k2[r];
  const int64_t v = none ? 0 : d.v[r];
  put_value(out, has(d.knull), &k, 4);
  put_value(out, none, &k2, 2);
  put_value(out, has(d.vnull), &v, 8);
  return out;
}

/* What a join must give, by the plain loop: the rows as bytes, sorted. */
std::vector<std::string> expect(const data_t &p, const data_t &b,
                                fx_join_kind_t kind, int nkeys) {
  std::vector<std::string> out;
  auto is_null = [](const data_t &d, size_t r) {
    return std::find(d.knull.begin(), d.knull.end(), r) != d.knull.end();
  };
  std::vector<uint8_t> hit(b.k.size(), 0);
  const bool semi_anti = FX_JOIN_SEMI == kind || FX_JOIN_ANTI == kind;
  for (size_t i = 0; i < p.k.size(); ++i) {
    bool matched = false;
    for (size_t j = 0; j < b.k.size(); ++j) {
      if (is_null(p, i) || is_null(b, j) || p.k[i] != b.k[j])
        continue;
      if (2 == nkeys && p.k2[i] != b.k2[j])
        continue;
      matched = true;
      hit[j] = 1;
      if (!semi_anti)
        out.push_back(encode(p, i) + encode(b, j));
    }
    if (FX_JOIN_SEMI == kind && matched)
      out.push_back(encode(p, i));
    if (FX_JOIN_ANTI == kind && !matched)
      out.push_back(encode(p, i));
    if (!matched && (FX_JOIN_LEFT == kind || FX_JOIN_FULL == kind))
      out.push_back(encode(p, i) + encode(b, -1));
  }
  if (FX_JOIN_RIGHT == kind || FX_JOIN_FULL == kind) {
    for (size_t j = 0; j < b.k.size(); ++j) {
      if (!hit[j])
        out.push_back(encode(p, -1) + encode(b, j));
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

/* The plan of a join of the two sides on one key or two. */
fx_join_plan_t plan_of(fx_join_kind_t kind, int nkeys) {
  fx_join_plan_t p;
  p.kind = kind;
  p.probe_columns = TYPES3;
  p.build_columns = TYPES3;
  p.probe_keys = {0};
  p.build_keys = {0};
  if (2 == nkeys) {
    p.probe_keys.push_back(1);
    p.build_keys.push_back(1);
  }
  return p;
}

/*
 * Run a join to its end: the rows, as bytes, sorted, in out, and the
 * number of results in batches. The join's counts go to *stats. Returns 0,
 * or -1 with fx's error as it was.
 */
int run(const fx_join_plan_t &plan, mem_source_t &build, mem_source_t &probe,
        std::vector<std::string> &out, int *batches = nullptr,
        fx_stats_t *stats = nullptr) {
  fx_join_t *j = nullptr;
  if (0 != fx_join_open(plan, mem_src(build), mem_src(probe), j))
    return -1;
  std::vector<fx_type_t> types;
  REQUIRE(0 == fx_join_result_types(plan, types));
  fx_result_t r;
  int rc;
  int nb = 0;
  while (0 == (rc = fx_join_next(j, r))) {
    ++nb;
    CHECK(r.n <= FX_BATCH_MAX);
    for (uint32_t i = 0; i < r.n; ++i) {
      std::string row;
      for (size_t c = 0; c < r.cols.size(); ++c) {
        const uint32_t w = types[c] == TY_EVAL_I16   ? 2
                           : types[c] == TY_EVAL_I32 ? 4
                           : types[c] == TY_EVAL_I64 ? 8
                                                     : 1;
        put_value(row, 0 != r.cols[c].flags[i],
                  static_cast<const char *>(r.cols[c].values) + i * w, w);
      }
      out.push_back(std::move(row));
    }
  }
  if (stats)
    fx_join_stats(j, *stats);
  fx_join_close(j);
  if (batches)
    *batches = nb;
  if (rc < 0)
    return -1;
  std::sort(out.begin(), out.end());
  return 0;
}

const fx_join_kind_t KINDS[] = {FX_JOIN_INNER, FX_JOIN_LEFT, FX_JOIN_RIGHT,
                                FX_JOIN_FULL,  FX_JOIN_SEMI, FX_JOIN_ANTI};

} // namespace

// Verify each kind of join gives what a plain loop over both sides gives.
// 1. Make two sides with nulls in the key, repeated keys, and a second key.
// 2. For each kind, on one key and on two, run the join in memory, in
//    batches of 700 and 311 rows.
// 3. Confirm the rows are those of the loop, and each source was closed
//    once.
TEST_CASE("join: each kind, in memory") {
  const data_t p = make_data(3000, 1500, 11), b = make_data(2000, 2000, 29);
  for (fx_join_kind_t kind : KINDS) {
    for (int nkeys : {1, 2}) {
      INFO("kind ", kind, ", keys ", nkeys);
      mem_source_t sp = source_of(p, 700), sb = source_of(b, 311);
      std::vector<std::string> got;
      REQUIRE(0 == run(plan_of(kind, nkeys), sb, sp, got));
      const std::vector<std::string> want = expect(p, b, kind, nkeys);
      CHECK(want.size() > 100);
      CHECK(want == got);
      CHECK(1 == sp.closed);
      CHECK(1 == sb.closed);
    }
  }
}

// Verify each kind gives the same rows past the memory limit, where whole
// partitions go to files and are joined again.
// 1. Run each kind with limits that hold a part of the build side, and
//    one that holds almost none, so that a round splits again.
// 2. Confirm the rows are those of the loop.
// 3. Confirm files were made, each one was deleted, and the host's bytes
//    are those of the files it heard of.
TEST_CASE("join: each kind, past the limit") {
  const data_t p = make_data(3000, 1500, 11), b = make_data(2000, 2000, 29);
  for (uint64_t limit : {60000, 25000, 9000}) {
    for (fx_join_kind_t kind : KINDS) {
      INFO("kind ", kind, ", limit ", limit);
      fake_spill_t fake;
      fx_join_plan_t plan = plan_of(kind, 1);
      plan.memory_limit = limit;
      plan.spill = spill_of(fake);
      mem_source_t sp = source_of(p, 700), sb = source_of(b, 311);
      std::vector<std::string> got;
      REQUIRE(0 == run(plan, sb, sp, got));
      CHECK(expect(p, b, kind, 1) == got);
      CHECK(fake.grows > 0);
      CHECK(0 == fake.live());
      uint64_t gone_bytes = 0;
      for (auto &g : fake.gone)
        gone_bytes += g.second;
      CHECK(fake.granted == gone_bytes);
      CHECK(1 == sp.closed);
      CHECK(1 == sb.closed);
    }
  }
}

// Verify a join whose build rows need one level of spill more than fx has
// fails, and leaves no file (ISSUE.md 8.9). fx has ten levels: the test lets
// fewer spill.
// 1. Join each kind with a limit of 9,000, and count its levels of spill: two
//    or more.
// 2. Let as many levels spill: the same rows.
// 3. Let each smaller number spill, down to none: FX_ERR_LIMIT, which says
//    why. Each file made was deleted once, none is left, and each source is
//    closed once. With no level, no file was made.
TEST_CASE("join: more levels than fx has") {
  const data_t p = make_data(3000, 1500, 11), b = make_data(2000, 2000, 29);
  for (fx_join_kind_t kind : KINDS) {
    // 1.
    std::vector<std::string> want;
    fx_stats_t st;
    fx_join_plan_t plan = plan_of(kind, 1);
    plan.memory_limit = 9000;
    {
      fake_spill_t fake;
      plan.spill = spill_of(fake);
      mem_source_t sp = source_of(p, 700), sb = source_of(b, 311);
      REQUIRE(0 == run(plan, sb, sp, want, nullptr, &st));
      REQUIRE(st.spill_depth >= 2);
    }
    for (int levels = static_cast<int>(st.spill_depth); levels >= 0; --levels) {
      INFO("kind ", kind, ", levels ", levels);
      const spill_levels_t few(levels);
      fake_spill_t fake;
      plan.spill = spill_of(fake);
      mem_source_t sp = source_of(p, 700), sb = source_of(b, 311);
      std::vector<std::string> got;
      if (levels == static_cast<int>(st.spill_depth)) {
        // 2.
        REQUIRE(0 == run(plan, sb, sp, got));
        CHECK(want == got);
      } else {
        // 3.
        CHECK(-1 == run(plan, sb, sp, got));
        CHECK(FX_ERR_LIMIT == fx_errnum());
        CHECK(std::string(fx_errmsg()).find("do not split") !=
              std::string::npos);
      }
      CHECK((levels > 0) == !fake.gone.empty());
      uint64_t gone_bytes = 0;
      for (const auto &g : fake.gone)
        gone_bytes += g.second;
      CHECK(fake.granted == gone_bytes);
      CHECK(0 == fake.live());
      CHECK(1 == sp.closed);
      CHECK(1 == sb.closed);
    }
  }
}

// Verify two joins on two threads spill to one directory, and do not meet in
// its files (ISSUE.md 8.9).
// 1. Make two pairs of sides, and what the loop gives for each.
// 2. For each kind, join each pair with a limit of 9,000 on a thread of its
//    own, both with the files of the other in the directory
//    (spill_side_by_side).
// 3. Confirm each gives its own rows.
TEST_CASE("join: two threads in one directory") {
  // 1.
  const data_t p[2] = {make_data(3000, 1500, 11), make_data(2500, 1500, 17)};
  const data_t b[2] = {make_data(2000, 2000, 29), make_data(2200, 1800, 31)};
  for (fx_join_kind_t kind : KINDS) {
    INFO("kind ", kind);
    // 2.
    std::vector<std::string> got[2];
    int rc[2] = {-1, -1};
    spill_side_by_side([&](int t, const fx_spill_t &spill) {
      fx_join_plan_t plan = plan_of(kind, 1);
      plan.memory_limit = 9000;
      plan.spill = spill;
      mem_source_t sp = source_of(p[t], 700), sb = source_of(b[t], 311);
      rc[t] = run(plan, sb, sp, got[t]);
    });
    // 3.
    for (int t = 0; t < 2; ++t) {
      CHECK(0 == rc[t]);
      CHECK(expect(p[t], b[t], kind, 1) == got[t]);
    }
  }
}

// Verify a join counts the rows of its two sides and of its result, the same
// whether it spills or not, and what it spills.
// 1. Run each kind with no limit, and confirm the counts, and no spill.
// 2. Run it with limits that take one level of spill, and more.
// 3. Confirm the same counts of rows, the children's left out.
// 4. Confirm the bytes are those of the files the host heard of, and a
//    smaller limit goes no less deep.
TEST_CASE("join: the counts") {
  const data_t p = make_data(3000, 1500, 11), b = make_data(2000, 2000, 29);
  for (fx_join_kind_t kind : KINDS) {
    uint32_t depth = 0;
    for (uint64_t limit : {0, 60000, 25000, 9000}) {
      INFO("kind ", kind, ", limit ", limit);
      fake_spill_t fake;
      fx_join_plan_t plan = plan_of(kind, 1);
      if (limit) {
        plan.memory_limit = limit;
        plan.spill = spill_of(fake);
      }
      mem_source_t sp = source_of(p, 700), sb = source_of(b, 311);
      std::vector<std::string> got;
      fx_stats_t st;
      REQUIRE(0 == run(plan, sb, sp, got, nullptr, &st));
      CHECK(3000 == st.rows_in);
      CHECK(2000 == st.build_rows);
      CHECK(got.size() == st.rows_out);
      CHECK(0 == st.rows_removed);
      uint64_t file_bytes = 0;
      for (const auto &g : fake.gone)
        file_bytes += g.second;
      CHECK(file_bytes == st.spill_bytes);
      CHECK((limit > 0) == (st.spill_rows > 0));
      CHECK((limit > 0) == (st.spill_depth > 0));
      CHECK(st.spill_depth >= depth);
      depth = st.spill_depth;
    }
    CHECK(depth > 1);
  }
}

// Verify that a join reads no dictionary code of a dead row, on either side,
// and that a live row's code past the dictionary is an error.
// 1. Join a dictionary column to itself, the second row of one side with a
//    code out of range, and dead on both: one pair comes.
// 2. Make that row live on its side, and confirm the error.
TEST_CASE("join: a dictionary code of a dead row") {
  for (bool build_bad : {true, false}) {
    for (uint8_t dead : {TY_VEC_NOTVALID, 0}) {
      CAPTURE(build_bad);
      CAPTURE(dead);
      auto side = [&](bool bad) {
        mem_batch_t b;
        b.n = 2;
        b.cols.push_back(
            dict_of<int64_t>({42}, {0, static_cast<uint16_t>(bad ? 1 : 0)}));
        b.dead = {0, bad ? dead : static_cast<uint8_t>(TY_VEC_NOTVALID)};
        mem_source_t s;
        s.batches.push_back(std::move(b));
        return s;
      };
      mem_source_t build = side(build_bad), probe = side(!build_bad);
      fx_join_plan_t plan;
      plan.probe_columns = plan.build_columns = {TY_EVAL_I64};
      plan.probe_keys = plan.build_keys = {0};
      fx_join_t *j;
      fx_result_t r;
      REQUIRE(0 == fx_join_open(plan, mem_src(build), mem_src(probe), j));
      if (dead) {
        // 1.
        REQUIRE(0 == fx_join_next(j, r));
        CHECK(1 == r.n);
        CHECK(42 == result_at<int64_t>(r.cols[0], 0));
        CHECK(42 == result_at<int64_t>(r.cols[1], 0));
        CHECK(1 == fx_join_next(j, r));
      } else {
        // 2.
        CHECK(-1 == fx_join_next(j, r));
        CHECK(FX_ERR_INVALID == fx_errnum());
      }
      fx_join_close(j);
    }
  }
}

// Verify the limit counts the table of the rows that a join has, and not of
// the rows its last block has room for (ISSUE.md 2.57).
// 1. Take one key and no spill, so the blocks are full but the last. A row has
//    32 bytes, and a limit of 38,272 makes blocks of 18 rows. A table is of
//    1,024 slots for 683 rows, and of 2,048 for 684.
// 2. Join 684 rows, which take 38 blocks and the larger table: 21,888 and
//    16,384 bytes, which are the limit. Confirm the join gives them all.
// 3. Take one byte from the limit. Confirm 684 rows fail with FX_ERR_LIMIT.
// 4. Confirm 683 rows, with room for one more in the last block, still fit.
TEST_CASE("join: the limit at the row that doubles the table") {
  // 1.
  const auto join_rows = [](uint32_t n, uint64_t limit, long &rows) {
    fx_join_plan_t plan;
    plan.probe_columns = plan.build_columns = {TY_EVAL_I32};
    plan.probe_keys = plan.build_keys = {0};
    plan.memory_limit = limit;
    mem_source_t sb, sp;
    mem_batch_t b;
    b.n = n;
    b.cols = {col_of(std::vector<int32_t>(n, 7))};
    sb.batches.push_back(std::move(b));
    mem_batch_t pb;
    pb.n = 1;
    pb.cols = {col_of(std::vector<int32_t>{7})};
    sp.batches.push_back(std::move(pb));
    fx_join_t *j = nullptr;
    REQUIRE(0 == fx_join_open(plan, mem_src(sb), mem_src(sp), j));
    fx_result_t r;
    int rc;
    rows = 0;
    while (0 == (rc = fx_join_next(j, r)))
      rows += r.n;
    fx_join_close(j);
    return rc;
  };
  long rows = 0;
  // 2.
  CHECK(1 == join_rows(684, 38272, rows));
  CHECK(684 == rows);
  // 3.
  CHECK(-1 == join_rows(684, 38271, rows));
  CHECK(FX_ERR_LIMIT == fx_errnum());
  // 4.
  CHECK(1 == join_rows(683, 38271, rows));
  CHECK(683 == rows);
}

// Verify a join on two keys, and one with a dictionary column and dead rows,
// past the limit.
// 1. Run a full join on two keys with a spill.
// 2. Run a join whose probe key is a dictionary, and whose build side has
//    dead rows, with a spill, against the loop on the live rows.
TEST_CASE("join: two keys, a dictionary and dead rows") {
  const data_t p = make_data(2500, 900, 5), b = make_data(1800, 900, 6);
  fake_spill_t fake;
  fx_join_plan_t plan = plan_of(FX_JOIN_FULL, 2);
  plan.memory_limit = 20000;
  plan.spill = spill_of(fake);
  mem_source_t sp = source_of(p, 500), sb = source_of(b, 500);
  std::vector<std::string> got;
  REQUIRE(0 == run(plan, sb, sp, got));
  CHECK(expect(p, b, FX_JOIN_FULL, 2) == got);
  CHECK(0 == fake.live());

  // 2.
  data_t live = b; /* the build rows that are not dead: every 4th is */
  mem_source_t sb2 = source_of(b, 600);
  size_t row = 0;
  for (mem_batch_t &mb : sb2.batches) {
    mb.dead.assign(mb.n, 0);
    for (uint32_t i = 0; i < mb.n; ++i, ++row)
      mb.dead[i] = 0 == row % 4;
  }
  live.k.clear();
  live.k2.clear();
  live.v.clear();
  live.knull.clear();
  live.vnull.clear();
  for (size_t r = 0; r < b.k.size(); ++r) {
    if (0 == r % 4)
      continue;
    const uint32_t at = static_cast<uint32_t>(live.k.size());
    live.k.push_back(b.k[r]);
    live.k2.push_back(b.k2[r]);
    live.v.push_back(b.v[r]);
    if (std::find(b.knull.begin(), b.knull.end(), r) != b.knull.end())
      live.knull.push_back(at);
    if (std::find(b.vnull.begin(), b.vnull.end(), r) != b.vnull.end())
      live.vnull.push_back(at);
  }
  // The probe's key column as a dictionary of the 900 keys, with no nulls
  // in it or in the value, in batches of 1,000.
  data_t pd = p;
  pd.knull.clear();
  pd.vnull.clear();
  mem_source_t sp2;
  std::vector<int32_t> dict(900);
  for (int i = 0; i < 900; ++i)
    dict[i] = i;
  for (uint32_t from = 0; from < pd.k.size(); from += 1000) {
    const uint32_t to = std::min<uint32_t>(pd.k.size(), from + 1000);
    mem_batch_t mb;
    mb.n = to - from;
    mb.cols.push_back(dict_of(
        dict, std::vector<uint16_t>(pd.k.begin() + from, pd.k.begin() + to)));
    mb.cols.push_back(
        col_of(std::vector<int16_t>(pd.k2.begin() + from, pd.k2.begin() + to)));
    mb.cols.push_back(
        col_of(std::vector<int64_t>(pd.v.begin() + from, pd.v.begin() + to)));
    sp2.batches.push_back(std::move(mb));
  }
  fake_spill_t fake2;
  fx_join_plan_t plan2 = plan_of(FX_JOIN_LEFT, 1);
  plan2.memory_limit = 15000;
  plan2.spill = spill_of(fake2);
  std::vector<std::string> got2;
  REQUIRE(0 == run(plan2, sb2, sp2, got2));
  CHECK(expect(pd, live, FX_JOIN_LEFT, 1) == got2);
  CHECK(0 == fake2.live());
}

// Verify a repeated key gives more rows than a result takes, over more than
// one batch, and that semi and anti give a row once.
// 1. Join one probe row to 20,005 build rows of the same key.
// 2. Confirm 20,005 rows came, in 3 batches or more, and 3 times as many
//    for a probe of 3 rows of that key.
// 3. Confirm semi gives the probe row once, and anti gives none.
TEST_CASE("join: a key that repeats") {
  data_t b;
  const int NB = 2 * FX_BATCH_MAX + 5;
  for (int i = 0; i < NB; ++i) {
    b.k.push_back(7);
    b.k2.push_back(0);
    b.v.push_back(i);
  }
  data_t p;
  for (int i = 0; i < 3; ++i) {
    p.k.push_back(7);
    p.k2.push_back(0);
    p.v.push_back(100 + i);
  }
  data_t p1;
  p1.k = {7};
  p1.k2 = {0};
  p1.v = {1};
  {
    mem_source_t sp = source_of(p1, 10), sb = source_of(b, 1000);
    std::vector<std::string> got;
    int nb = 0;
    REQUIRE(0 == run(plan_of(FX_JOIN_INNER, 1), sb, sp, got, &nb));
    CHECK(NB == got.size());
    CHECK(nb >= 3);
  }
  {
    mem_source_t sp = source_of(p, 10), sb = source_of(b, 1000);
    std::vector<std::string> got;
    REQUIRE(0 == run(plan_of(FX_JOIN_INNER, 1), sb, sp, got));
    CHECK(3 * NB == got.size());
    CHECK(expect(p, b, FX_JOIN_INNER, 1) == got);
  }
  {
    mem_source_t sp = source_of(p, 10), sb = source_of(b, 1000);
    std::vector<std::string> got;
    REQUIRE(0 == run(plan_of(FX_JOIN_SEMI, 1), sb, sp, got));
    CHECK(3 == got.size());
  }
  {
    mem_source_t sp = source_of(p, 10), sb = source_of(b, 1000);
    std::vector<std::string> got;
    REQUIRE(0 == run(plan_of(FX_JOIN_ANTI, 1), sb, sp, got));
    CHECK(got.empty());
  }
}

// Verify a side with no rows gives what each kind says.
// 1. For each kind run with an empty build side, then an empty probe side,
//    then both empty, in memory and with a spill.
// 2. Confirm the rows are those of the loop.
TEST_CASE("join: an empty side") {
  const data_t full = make_data(500, 100, 3);
  const data_t none;
  for (fx_join_kind_t kind : KINDS) {
    for (int which = 0; which < 3; ++which) {
      INFO("kind ", kind, ", empty ", which);
      const data_t &pp = 0 == which ? full : none;
      const data_t &b = 1 == which ? full : none;
      fake_spill_t fake;
      fx_join_plan_t plan = plan_of(kind, 1);
      plan.spill = spill_of(fake);
      mem_source_t sp = source_of(pp, 200), sb = source_of(b, 200);
      std::vector<std::string> got;
      REQUIRE(0 == run(plan, sb, sp, got));
      CHECK(expect(pp, b, kind, 1) == got);
      CHECK(0 == fake.live());
    }
  }
}

// Verify a build side that keeps no row leaves the probe side unread,
// where the kind gives nothing then (ISSUE 2.27).
// 1. Make a probe side of 500 rows, and two build sides: one with no row,
//    and one whose every key is null.
// 2. Run each kind against each.
// 3. Confirm the rows are those of the loop.
// 4. Confirm an inner, a right and a semi join read no probe batch, and
//    the others read all of them.
TEST_CASE("join: a build side that keeps no row") {
  const data_t p = make_data(500, 100, 3);
  data_t nulls = make_data(300, 100, 5);
  nulls.knull.clear();
  for (uint32_t r = 0; r < nulls.k.size(); ++r)
    nulls.knull.push_back(r);
  const data_t none;
  for (fx_join_kind_t kind : KINDS) {
    for (const data_t *b : {&none, const_cast<const data_t *>(&nulls)}) {
      INFO("kind ", kind, ", build rows ", b->k.size());
      mem_source_t sp = source_of(p, 200), sb = source_of(*b, 100);
      std::vector<std::string> got;
      REQUIRE(0 == run(plan_of(kind, 1), sb, sp, got));
      CHECK(expect(p, *b, kind, 1) == got);
      const bool unread = FX_JOIN_INNER == kind || FX_JOIN_RIGHT == kind ||
                          FX_JOIN_SEMI == kind;
      CHECK(sp.pos == (unread ? 0 : sp.batches.size()));
      CHECK(1 == sp.closed);
    }
  }
}

// Verify a spilled partition with nothing to join deletes its files when it
// is skipped, and not when the join closes (ISSUE 1.20).
// 1. Make 3,000 build rows of 900 keys, and 20 probe rows of one key.
// 2. Run an inner join under a limit of 20,000, with a spill: the build rows
//    spill to many partitions, and the probe rows to one. A partition with
//    no probe file gives no row, and is skipped.
// 3. Confirm the rows equal the loop's, and no file is live at the end of
//    the join, before its close.
TEST_CASE("join: a skipped partition deletes its files") {
  // 1.
  const data_t b = make_data(3000, 900, 11);
  data_t p;
  for (int i = 0; i < 20; ++i) {
    p.k.push_back(7);
    p.k2.push_back(0);
    p.v.push_back(i);
  }
  // 2.
  fake_spill_t fake;
  fx_join_plan_t plan = plan_of(FX_JOIN_INNER, 1);
  plan.memory_limit = 20000;
  plan.spill = spill_of(fake);
  mem_source_t sp = source_of(p, 10), sb = source_of(b, 500);
  fx_join_t *j = nullptr;
  REQUIRE(0 == fx_join_open(plan, mem_src(sb), mem_src(sp), j));
  fx_result_t r;
  size_t rows = 0;
  int rc;
  while (0 == (rc = fx_join_next(j, r)))
    rows += r.n;
  // 3.
  CHECK(1 == rc);
  CHECK(expect(p, b, FX_JOIN_INNER, 1).size() == rows);
  CHECK(fake.gone.size() > 2);
  CHECK(0 == fake.live());
  fx_join_close(j);
  CHECK(0 == fake.live());
}

// Verify a key that does not split is joined in memory, past the limit, if
// the join has a spill, and fails with the limit if it has none.
// 1. Join 3,000 build rows of one key under a limit of 20,000, with a spill.
// 2. Confirm the 3,000 rows, after 2 levels of files and not 10, no file
//    left, and both sources closed.
// 3. Run it again with no spill: FX_ERR_LIMIT. Run it with a limit that
//    holds the rows: the same 3,000 rows.
TEST_CASE("join: a hot key") {
  data_t b;
  for (int i = 0; i < 3000; ++i) {
    b.k.push_back(7);
    b.k2.push_back(0);
    b.v.push_back(i);
  }
  data_t p;
  p.k = {7, 8};
  p.k2 = {0, 0};
  p.v = {1, 2};
  {
    fake_spill_t fake;
    fx_join_plan_t plan = plan_of(FX_JOIN_INNER, 1);
    plan.memory_limit = 20000;
    plan.spill = spill_of(fake);
    mem_source_t sp = source_of(p, 10), sb = source_of(b, 500);
    std::vector<std::string> got;
    REQUIRE(0 == run(plan, sb, sp, got));
    CHECK(3000 == got.size());
    CHECK(fake.gone.size() <= 8); /* it stops at the 2nd level, not the 10th */
    CHECK(0 == fake.live());
    CHECK(1 == sp.closed);
    CHECK(1 == sb.closed);
  }
  {
    fx_join_plan_t plan = plan_of(FX_JOIN_INNER, 1);
    plan.memory_limit = 20000;
    mem_source_t sp = source_of(p, 10), sb = source_of(b, 500);
    std::vector<std::string> got;
    CHECK(-1 == run(plan, sb, sp, got));
    CHECK(FX_ERR_LIMIT == fx_errnum());
  }
  {
    fx_join_plan_t plan = plan_of(FX_JOIN_INNER, 1);
    plan.memory_limit = 1 << 20;
    mem_source_t sp = source_of(p, 10), sb = source_of(b, 500);
    std::vector<std::string> got;
    REQUIRE(0 == run(plan, sb, sp, got));
    CHECK(3000 == got.size());
  }
}

// Verify a hot key whose rows pass group_fits() but not fits() is joined,
// and does not fail after splitting down to the last level.
// 1. Make a build side of 337 rows of one key. They and their table take
//    17,576 bytes, and fit a limit of 17,700. Their 57 blocks of 6 rows and
//    the table take 17,776, and do not.
// 2. Join with a spill, and confirm all the rows come out.
// 3. Confirm it has files, stops at the 2nd level, and leaves no file.
TEST_CASE("join: a hot key between group_fits and fits") {
  data_t b;
  for (int i = 0; i < 337; ++i) {
    b.k.push_back(7);
    b.k2.push_back(0);
    b.v.push_back(i);
  }
  data_t p;
  p.k = {7, 8};
  p.k2 = {0, 0};
  p.v = {1, 2};
  fake_spill_t fake;
  fx_join_plan_t plan = plan_of(FX_JOIN_INNER, 1);
  plan.memory_limit = 17700;
  plan.spill = spill_of(fake);
  mem_source_t sp = source_of(p, 10), sb = source_of(b, 500);
  std::vector<std::string> got;
  REQUIRE(0 == run(plan, sb, sp, got));
  CHECK(337 == got.size());
  CHECK(!fake.gone.empty());
  CHECK(fake.gone.size() <= 8);
  CHECK(0 == fake.live());
}

// Verify a semi and an anti join tell the keys apart in the join of a hot key,
// which keeps the first row of each key only (ISSUE.md 2.29).
// 1. Find 60 keys that the first two levels put in one partition, so that the
//    second level takes their rows for a hot key. 60 keys also make the
//    table of that join grow twice, from 16 slots.
// 2. Make a build side of 50 rows of each of the first 40 keys, in turn, and
//    a probe side of all 60 keys, 2 rows each.
// 3. Join each kind with a limit of 1,000, which one row of each of the 40
//    keys outgrows: the rows are the loop's, no file is left, and it stops at
//    the 2nd level.
TEST_CASE("join: many keys in the partition of a hot key") {
  const std::vector<fx_type_t> type = {TY_EVAL_I32};
  const uint32_t sel = 0;
  // The partition of key k at a level.
  auto bucket = [&](int32_t k, int level) {
    const fx_key_col_t col = {TY_EVAL_I32, &k, nullptr};
    uint64_t h;
    fx_hash_keys(type, &col, &sel, 1, fx_spill_seed(level), &h);
    return fx_spill_bucket(h);
  };
  std::vector<int32_t> keys;
  for (int32_t k = 0; keys.size() < 60; ++k) {
    if (bucket(k, 0) == bucket(0, 0) && bucket(k, 1) == bucket(0, 1))
      keys.push_back(k);
  }
  data_t b, p;
  for (int i = 0; i < 40 * 50; ++i) {
    b.k.push_back(keys[i % 40]);
    b.k2.push_back(0);
    b.v.push_back(i);
  }
  for (int i = 0; i < 120; ++i) {
    p.k.push_back(keys[i % 60]);
    p.k2.push_back(0);
    p.v.push_back(i);
  }
  for (fx_join_kind_t kind : KINDS) {
    INFO("kind ", kind);
    fake_spill_t fake;
    fx_join_plan_t plan = plan_of(kind, 1);
    plan.memory_limit = 1000;
    plan.spill = spill_of(fake);
    mem_source_t sp = source_of(p, 30), sb = source_of(b, 500);
    std::vector<std::string> got;
    REQUIRE(0 == run(plan, sb, sp, got));
    CHECK(expect(p, b, kind, 1) == got);
    CHECK(fake.gone.size() == 4); /* a file of each side, at two levels */
    CHECK(0 == fake.live());
  }
}

// Verify a semi and an anti join drop the rows of repeated keys before a
// partition goes to a file (ISSUE.md 2.44).
// 1. Make a build side of 3,000 rows of one key, and join it with a limit of
//    20,000 and with no spill: a semi and an anti join give the rows of the
//    loop, and an inner join, the control, fails with the limit.
// 2. Find 1,500 keys that the first level puts in the partition of that key.
//    Make a build side of 2 rows of the one key after each of them, with a
//    null key now and then, and a probe side of some of them and as many
//    keys that are not there.
// 3. Join it with a spill: the rows are the loop's, and no file is left. The
//    keys alone do not fit, so a semi and an anti join need two levels. The
//    control needs more, as the one key goes down with a few others.
TEST_CASE("join: a semi or an anti join drops repeated keys") {
  const fx_join_kind_t kinds[] = {FX_JOIN_SEMI, FX_JOIN_ANTI, FX_JOIN_INNER};
  auto add = [](data_t &d, int32_t k) {
    d.k.push_back(k);
    d.k2.push_back(0);
    d.v.push_back(static_cast<int64_t>(d.v.size()));
  };
  // 1.
  {
    data_t b, p;
    for (int i = 0; i < 3000; ++i)
      add(b, 7);
    add(p, 7);
    add(p, 8);
    for (fx_join_kind_t kind : kinds) {
      INFO("kind ", kind);
      fx_join_plan_t plan = plan_of(kind, 2);
      plan.memory_limit = 20000;
      mem_source_t sp = source_of(p, 10), sb = source_of(b, 500);
      std::vector<std::string> got;
      if (FX_JOIN_INNER == kind) {
        CHECK(-1 == run(plan, sb, sp, got));
        CHECK(FX_ERR_LIMIT == fx_errnum());
        continue;
      }
      REQUIRE(0 == run(plan, sb, sp, got));
      CHECK(expect(p, b, kind, 2) == got);
    }
  }
  // 2.
  const std::vector<fx_type_t> type = {TY_EVAL_I32};
  const uint32_t sel = 0;
  // The partition of key k at the first level.
  auto bucket = [&](int32_t k) {
    const fx_key_col_t col = {TY_EVAL_I32, &k, nullptr};
    uint64_t h;
    fx_hash_keys(type, &col, &sel, 1, fx_spill_seed(0), &h);
    return fx_spill_bucket(h);
  };
  std::vector<int32_t> keys;
  for (int32_t k = 8; keys.size() < 1500; ++k) {
    if (bucket(k) == bucket(7))
      keys.push_back(k);
  }
  data_t b, p;
  for (size_t i = 0; i < keys.size(); ++i) {
    add(b, keys[i]);
    add(b, 7);
    if (0 == i % 100)
      b.knull.push_back(static_cast<uint32_t>(b.k.size()) - 1);
    add(b, 7);
    if (0 == i % 10) {
      add(p, keys[i]);
      add(p, -keys[i]);
    }
  }
  add(p, 7);
  for (fx_join_kind_t kind : kinds) {
    INFO("kind ", kind);
    fake_spill_t fake;
    fx_join_plan_t plan = plan_of(kind, 1);
    plan.memory_limit = 20000;
    plan.spill = spill_of(fake);
    mem_source_t sp = source_of(p, 30), sb = source_of(b, 500);
    std::vector<std::string> got;
    fx_stats_t stats;
    // 3.
    REQUIRE(0 == run(plan, sb, sp, got, nullptr, &stats));
    CHECK(expect(p, b, kind, 1) == got);
    CHECK(0 == fake.live());
    CHECK((FX_JOIN_INNER == kind) == (stats.spill_depth > 2));
  }
}

// Verify a right or full join gives the build rows with a null key, though
// they outgrow the memory limit: they match nothing, so they are not kept.
// 1. Make a build side of nulls null-key rows (key value 7) and 100 rows
//    of the keys 0 to 99, and a probe side of keys 0 to 49 and 20 nulls.
// 2. With 3,000 null rows and a limit of 20,000, with a spill and with
//    none, confirm a right and a full join give the rows of the loop.
// 3. With 25,000 null rows, more than 2 result batches, count the rows
//    and those with no probe row, and that no file is left.
TEST_CASE("join: null-key build rows past the limit") {
  auto build_side = [](uint32_t nulls) {
    data_t b;
    for (uint32_t r = 0; r < nulls + 100; ++r) {
      b.k.push_back(r < nulls ? 7 : static_cast<int32_t>(r - nulls));
      b.k2.push_back(0);
      b.v.push_back(r);
      if (r < nulls)
        b.knull.push_back(r);
    }
    return b;
  };
  data_t p;
  for (int r = 0; r < 70; ++r) {
    p.k.push_back(r < 50 ? r : 7);
    p.k2.push_back(0);
    p.v.push_back(r);
    if (r >= 50)
      p.knull.push_back(r);
  }
  for (fx_join_kind_t kind : {FX_JOIN_RIGHT, FX_JOIN_FULL}) {
    const data_t b = build_side(3000);
    for (bool spill : {true, false}) {
      INFO("kind ", kind, ", spill ", spill);
      fake_spill_t fake;
      fx_join_plan_t plan = plan_of(kind, 1);
      plan.memory_limit = 20000;
      if (spill)
        plan.spill = spill_of(fake);
      mem_source_t sp = source_of(p, 30), sb = source_of(b, 500);
      std::vector<std::string> got;
      REQUIRE(0 == run(plan, sb, sp, got));
      CHECK(expect(p, b, kind, 1) == got);
      CHECK(0 == fake.live());
      CHECK(1 == sp.closed);
      CHECK(1 == sb.closed);
    }
    const data_t big = build_side(25000);
    fake_spill_t fake;
    fx_join_plan_t plan = plan_of(kind, 1);
    plan.memory_limit = 20000;
    plan.spill = spill_of(fake);
    mem_source_t sp = source_of(p, 30), sb = source_of(big, 700);
    std::vector<std::string> got;
    int batches = 0;
    REQUIRE(0 == run(plan, sb, sp, got, &batches));
    // 50 pairs, 25,000 and 50 build rows alone, and for a full join the 20
    // probe rows with a null key.
    CHECK(got.size() == 25100 + (FX_JOIN_FULL == kind ? 20 : 0));
    // The k2 of the probe side is never null: a null flag at byte 5 is a
    // build row with no probe row.
    size_t no_probe = 0;
    for (const std::string &row : got)
      no_probe += 1 == row[5];
    CHECK(25050 == no_probe);
    CHECK(batches >= 3);
    CHECK(0 == fake.live());
    CHECK(1 == sp.closed);
    CHECK(1 == sb.closed);
  }
}

// Verify a host that refuses a file's growth, or stops the join, ends it
// with FX_ERR_SPILL or FX_ERR_INTERRUPTED, and every file is deleted.
// 1. For the 1st, 4th and 9th call of grow, run a join that spills with
//    that call refused, then with the 3rd, and 20th call of check stopping.
// 2. Confirm the join fails with that code if the call was made, and
//    gives the right rows if it was not.
// 3. Confirm no file is left, both sources closed once, and the host was
//    not asked again after a refusal.
TEST_CASE("join: a host that refuses or stops") {
  const data_t p = make_data(3000, 1500, 11), b = make_data(2000, 2000, 29);
  const std::vector<std::string> want = expect(p, b, FX_JOIN_FULL, 1);
  for (int mode = 0; mode < 2; ++mode) {
    for (int at : {1, 4, 9, 3, 20}) {
      fake_spill_t fake;
      if (0 == mode)
        fake.fail_at = at;
      else
        fake.stop_at = at;
      fx_join_plan_t plan = plan_of(FX_JOIN_FULL, 1);
      plan.memory_limit = 25000;
      plan.spill = spill_of(fake);
      plan.cancel = cancel_of(fake);
      mem_source_t sp = source_of(p, 700), sb = source_of(b, 311);
      std::vector<std::string> got;
      const int rc = run(plan, sb, sp, got);
      const int made = 0 == mode ? fake.grows : fake.checks;
      if (made >= at) {
        CHECK(-1 == rc);
        CHECK((0 == mode ? FX_ERR_SPILL : FX_ERR_INTERRUPTED) == fx_errnum());
        CHECK(at == made);
      } else {
        CHECK(0 == rc);
        CHECK(want == got);
      }
      CHECK(0 == fake.live());
      CHECK(1 == sp.closed);
      CHECK(1 == sb.closed);
    }
  }
}

// Verify a plan that does not fit is refused, and both sources are closed.
// 1. Give keys of different types, a float key, a decimal key of either
//    width (ISSUE.md 8.7), no keys, a key that is not a column, a spill with
//    hooks and no directory, a kind that is none of the six, and a column of an
//    unknown type (ISSUE.md 1.15).
// 2. Confirm each fails with its code and closes both sources.
TEST_CASE("join: a plan that is refused") {
  struct bad_t {
    fx_join_plan_t plan;
    fx_errnum_t code;
  };
  std::vector<bad_t> bad;
  {
    fx_join_plan_t p = plan_of(FX_JOIN_INNER, 1);
    p.build_keys = {1};
    bad.push_back({p, FX_ERR_INVALID}); /* i32 against i16 */
  }
  {
    fx_join_plan_t p = plan_of(FX_JOIN_INNER, 1);
    p.probe_columns[0] = p.build_columns[0] = TY_EVAL_F64;
    bad.push_back({p, FX_ERR_UNSUPPORTED});
  }
  for (fx_type_t type : {TY_EVAL_D64, TY_EVAL_D128}) {
    // As the only key, and as the second of two.
    fx_join_plan_t p = plan_of(FX_JOIN_INNER, 1);
    p.probe_columns[0] = p.build_columns[0] = type;
    bad.push_back({p, FX_ERR_UNSUPPORTED});
    p = plan_of(FX_JOIN_INNER, 2);
    p.probe_columns[1] = p.build_columns[1] = type;
    bad.push_back({p, FX_ERR_UNSUPPORTED});
  }
  {
    fx_join_plan_t p = plan_of(FX_JOIN_INNER, 1);
    p.probe_keys.clear();
    p.build_keys.clear();
    bad.push_back({p, FX_ERR_INVALID});
  }
  {
    fx_join_plan_t p = plan_of(FX_JOIN_INNER, 1);
    p.probe_keys = {9};
    bad.push_back({p, FX_ERR_INVALID});
  }
  {
    fx_join_plan_t p = plan_of(FX_JOIN_INNER, 1);
    p.spill.grow = f_grow;
    bad.push_back({p, FX_ERR_INVALID});
  }
  {
    // A kind that is none of the six.
    fx_join_plan_t p = plan_of(FX_JOIN_INNER, 1);
    p.kind = static_cast<fx_join_kind_t>(7);
    bad.push_back({p, FX_ERR_INVALID});
  }
  {
    // A column of a type fx does not know, off the key, on either side.
    fx_join_plan_t p = plan_of(FX_JOIN_INNER, 1);
    p.probe_columns[2] = static_cast<fx_type_t>(15);
    bad.push_back({p, FX_ERR_INVALID});
    p = plan_of(FX_JOIN_INNER, 1);
    p.build_columns[2] = static_cast<fx_type_t>(15);
    bad.push_back({p, FX_ERR_INVALID});
  }
  {
    // The same unknown type in both keys.
    fx_join_plan_t p = plan_of(FX_JOIN_INNER, 1);
    p.probe_columns[0] = p.build_columns[0] = static_cast<fx_type_t>(15);
    bad.push_back({p, FX_ERR_INVALID});
  }
  for (const bad_t &b : bad) {
    mem_source_t sp, sb;
    fx_join_t *j = nullptr;
    CHECK(-1 == fx_join_open(b.plan, mem_src(sb), mem_src(sp), j));
    CHECK(b.code == fx_errnum());
    CHECK(1 == sp.closed);
    CHECK(1 == sb.closed);
  }
}

namespace {

/* How many times a throwing source was closed. */
int throwing_closed = 0;

/* A source whose next throws what is not std::bad_alloc. */
int throwing_next(void *, uint32_t, fx_batch_t &) {
  throw std::runtime_error("a host's exception");
}

/* Count a close of the throwing source. */
void throwing_close(void *) { ++throwing_closed; }

} // namespace

// Verify the join's calls refuse what they must, as fx_next does
// (ISSUE.md 1.15).
// 1. A null join gives FX_ERR_INVALID.
// 2. A source that throws a std::runtime_error fails the call as -1, with
//    no exception out of fx.
// 3. A call after that failure gives FX_ERR_INVALID, and the close frees
//    both sources.
TEST_CASE("join: a null join, an exception, and a call after a failure") {
  // 1. A null join.
  fx_result_t r;
  CHECK(-1 == fx_join_next(nullptr, r));
  CHECK(FX_ERR_INVALID == fx_errnum());
  // 2. An exception from the build source, which the first call reads.
  const data_t p = make_data(100, 50, 5);
  mem_source_t sp = source_of(p, 50);
  fx_source_t sb = {throwing_next, throwing_close, nullptr};
  throwing_closed = 0;
  fx_join_t *j = nullptr;
  REQUIRE(0 == fx_join_open(plan_of(FX_JOIN_INNER, 1), sb, mem_src(sp), j));
  int rc = 0;
  CHECK_NOTHROW(rc = fx_join_next(j, r));
  CHECK(-1 == rc);
  // 3. The call after it.
  CHECK(-1 == fx_join_next(j, r));
  CHECK(FX_ERR_INVALID == fx_errnum());
  fx_join_close(j);
  CHECK(1 == throwing_closed);
  CHECK(1 == sp.closed);
}

// Verify a source that fails fails the join, on either side, and closes
// both.
// 1. Make the build source fail at its 2nd batch, then the probe source.
// 2. Confirm FX_ERR_SOURCE, both closed, and no file left.
TEST_CASE("join: a source that fails") {
  const data_t p = make_data(2000, 500, 1), b = make_data(1500, 500, 2);
  for (int side = 0; side < 2; ++side) {
    fake_spill_t fake;
    fx_join_plan_t plan = plan_of(FX_JOIN_INNER, 1);
    plan.memory_limit = 20000;
    plan.spill = spill_of(fake);
    mem_source_t sp = source_of(p, 500), sb = source_of(b, 500);
    (0 == side ? sb : sp).fail_at = 1;
    std::vector<std::string> got;
    CHECK(-1 == run(plan, sb, sp, got));
    CHECK(FX_ERR_SOURCE == fx_errnum());
    CHECK(1 == sp.closed);
    CHECK(1 == sb.closed);
    CHECK(0 == fake.live());
  }
}

// Verify random joins give what the plain loop gives: sizes, key ranges,
// limits, batch sizes and kinds all vary, so that the files, the rounds and
// the levels meet cases no one chose.
// 1. For 120 draws, make two sides of random sizes, with a key range that
//    gives few matches, many, or a hot key.
// 2. Run a random kind on one key or two, with a random limit from a few
//    blocks to unlimited, in random batches.
// 3. Confirm the rows are the loop's, or that the join failed with
//    FX_ERR_LIMIT because the build side did not fit, and no file is left.
TEST_CASE("join: random plans against the loop") {
  // FX_JOIN_SEED sets the seed, to look for a case in a long run.
  const char *env_seed = getenv("FX_JOIN_SEED");
  rng_t rng(env_seed ? strtoull(env_seed, nullptr, 0) : 0x5eed);
  int ran = 0, limited = 0;
  for (int draw = 0; draw < 120; ++draw) {
    const uint32_t np = static_cast<uint32_t>(rng.next() % 1500);
    const uint32_t nb = static_cast<uint32_t>(rng.next() % 1500);
    const uint32_t ranges[] = {1, 3, 50, 400, 5000};
    const uint32_t range = ranges[rng.next() % 5];
    const data_t p = make_data(np, range, rng.next());
    const data_t b = make_data(nb, range, rng.next());
    const fx_join_kind_t kind = KINDS[rng.next() % 6];
    const int nkeys = 1 + static_cast<int>(rng.next() % 2);
    const uint64_t limits[] = {3000, 8000, 20000, 60000, 1ull << 30};
    fake_spill_t fake;
    fx_join_plan_t plan = plan_of(kind, nkeys);
    plan.memory_limit = limits[rng.next() % 5];
    plan.spill = spill_of(fake);
    INFO("draw ", draw, ": probe ", np, ", build ", nb, ", range ", range,
         ", kind ", kind, ", keys ", nkeys, ", limit ", plan.memory_limit);
    mem_source_t sp = source_of(p, 1 + static_cast<uint32_t>(rng.next() % 900));
    mem_source_t sb = source_of(b, 1 + static_cast<uint32_t>(rng.next() % 900));
    std::vector<std::string> got;
    const int rc = run(plan, sb, sp, got);
    if (0 == rc) {
      CHECK(expect(p, b, kind, nkeys) == got);
      ++ran;
    } else {
      // Only a build side that does not split may fail: a few keys, many rows.
      INFO("error: ", std::string(fx_errmsg()));
      CHECK(FX_ERR_LIMIT == fx_errnum());
      CHECK(range <= 3);
      ++limited;
    }
    CHECK(0 == fake.live());
    CHECK(1 == sp.closed);
    CHECK(1 == sb.closed);
  }
  CHECK(ran > 60);
  CHECK(limited < 40);
}

namespace {

/* A row of the bool join test: a bool key or none, a second key, an id. */
struct bool_row_t {
  std::optional<bool> key;
  int32_t k2;
  int64_t id;
};

/* n rows of ids 0 to n - 1, a fifth with a null bool, and k2 under range. */
std::vector<bool_row_t> bool_rows(uint32_t n, uint32_t range, uint64_t seed) {
  rng_t rng(seed);
  std::vector<bool_row_t> rows;
  for (uint32_t r = 0; r < n; ++r) {
    const uint64_t x = rng.next() % 5;
    rows.push_back({0 == x ? std::nullopt : std::optional<bool>(x % 2),
                    static_cast<int32_t>(rng.next() % range), r});
  }
  return rows;
}

/* A source of the rows, 300 a batch. Odd bytes are under the nulls. With
 * dict, the bool is a dictionary of true and false. */
mem_source_t source_of(const std::vector<bool_row_t> &rows, bool dict) {
  mem_source_t s;
  for (size_t from = 0; from < rows.size(); from += 300) {
    const size_t to = std::min(rows.size(), from + 300);
    std::vector<uint8_t> key;
    std::vector<uint16_t> codes;
    std::vector<uint32_t> nulls;
    std::vector<int32_t> k2;
    std::vector<int64_t> id;
    for (size_t r = from; r < to; ++r) {
      const bool_row_t &row = rows[r];
      const uint32_t i = static_cast<uint32_t>(r - from);
      if (!row.key)
        nulls.push_back(i);
      key.push_back(static_cast<uint8_t>(row.key ? *row.key : i));
      codes.push_back(row.key ? !*row.key : i % 2);
      k2.push_back(row.k2);
      id.push_back(row.id);
    }
    mem_col_t k = col_of(key, nulls);
    if (dict) {
      const std::vector<uint8_t> flags = k.flags;
      k = dict_of<uint8_t>({1, 0}, codes);
      k.flags = flags;
    }
    mem_batch_t b;
    b.n = static_cast<uint32_t>(to - from);
    b.cols = {k, col_of(k2), col_of(id)};
    s.batches.push_back(std::move(b));
  }
  return s;
}

/* A pair of a result: the ids of its probe and build rows, -1 for none. */
using pair_t = std::pair<int64_t, int64_t>;

} // namespace

// Verify a join on a bool key matches false with false and true with true,
// and a null with nothing, whatever the byte under it (ISSUE.md 7.14).
// 1. Make two sides with both values and nulls: the probe's bool is flat, and
//    the build's is a dictionary.
// 2. For each kind, join on the bool alone in memory, and on the bool and an
//    int4 in memory and past the limit, through files.
// 3. Confirm the pairs of ids are those of a plain loop, and each bool given
//    is the row's own: null, or the byte 0 or 1.
TEST_CASE("join: a bool key") {
  for (int nkeys : {1, 2}) {
    // 1.
    const uint32_t n = 1 == nkeys ? 200 : 3000;
    const auto p = bool_rows(n, 1000, 7), b = bool_rows(n, 1000, 31);
    for (uint64_t limit : {uint64_t{1} << 30, uint64_t{25000}}) {
      if (1 == nkeys && 25000 == limit)
        continue; // two keys do not split: nothing would spill
      for (fx_join_kind_t kind : KINDS) {
        INFO("keys ", nkeys, ", limit ", limit, ", kind ", kind);
        // The loop.
        const bool semi_anti = FX_JOIN_SEMI == kind || FX_JOIN_ANTI == kind;
        std::vector<pair_t> want, got;
        std::vector<uint8_t> hit(b.size(), 0);
        for (const bool_row_t &x : p) {
          bool matched = false;
          for (const bool_row_t &y : b) {
            if (!x.key || !y.key || *x.key != *y.key ||
                (2 == nkeys && x.k2 != y.k2))
              continue;
            matched = true;
            hit[y.id] = 1;
            if (!semi_anti)
              want.push_back({x.id, y.id});
          }
          if (matched ? FX_JOIN_SEMI == kind
                      : FX_JOIN_ANTI == kind || FX_JOIN_LEFT == kind ||
                            FX_JOIN_FULL == kind)
            want.push_back({x.id, -1});
        }
        for (const bool_row_t &y : b) {
          if (!hit[y.id] && (FX_JOIN_RIGHT == kind || FX_JOIN_FULL == kind))
            want.push_back({-1, y.id});
        }

        // 2.
        fake_spill_t fake;
        fx_join_plan_t plan;
        plan.kind = kind;
        plan.probe_columns = {TY_EVAL_BOOL, TY_EVAL_I32, TY_EVAL_I64};
        plan.build_columns = plan.probe_columns;
        plan.probe_keys = {0};
        if (2 == nkeys)
          plan.probe_keys.push_back(1);
        plan.build_keys = plan.probe_keys;
        plan.memory_limit = limit;
        plan.spill = spill_of(fake);
        mem_source_t sp = source_of(p, false), sb = source_of(b, true);
        fx_join_t *j = nullptr;
        REQUIRE(0 == fx_join_open(plan, mem_src(sb), mem_src(sp), j));
        fx_result_t r;
        int rc, wrong = 0;
        // The id of a side in row i, whose columns start at c; -1 if none.
        auto side = [&](size_t c, uint32_t i, const auto &rows) -> int64_t {
          if (c >= r.cols.size() || r.cols[c + 2].flags[i])
            return -1;
          const int64_t id = result_at<int64_t>(r.cols[c + 2], i);
          const bool null = 0 != r.cols[c].flags[i];
          if (null != !rows[id].key ||
              (!null && result_at<uint8_t>(r.cols[c], i) != *rows[id].key))
            ++wrong;
          return id;
        };
        while (0 == (rc = fx_join_next(j, r))) {
          for (uint32_t i = 0; i < r.n; ++i)
            got.push_back({side(0, i, p), side(3, i, b)});
        }
        fx_join_close(j);

        // 3.
        CHECK(1 == rc);
        CHECK(0 == wrong);
        std::sort(want.begin(), want.end());
        std::sort(got.begin(), got.end());
        CHECK(want.size() > 20);
        CHECK(want == got);
        CHECK((25000 == limit) == (fake.grows > 0));
        CHECK(0 == fake.live());
      }
    }
  }
}

// Verify a join owns its spill's directory and prefix: the host may free its
// plan and both strings at once (ISSUE.md 7.13).
// 1. Make a plan that spills, with the strings in buffers of the test.
// 2. Open it, free the plan, and blank the buffers.
// 3. Run it to its end: it gives as many rows as the loop, and each file was
//    in the directory with the prefix.
TEST_CASE("join: the host frees its strings") {
  // 1.
  const data_t p = make_data(3000, 1500, 11), b = make_data(2000, 2000, 29);
  fake_spill_t fake;
  std::vector<char> dir(fake.dir.c_str(),
                        fake.dir.c_str() + fake.dir.size() + 1);
  char prefix[] = "a_prefix_longer_than_a_short_string";
  const std::string start = fake.dir + "/" + prefix + "-";
  auto plan = std::make_unique<fx_join_plan_t>(plan_of(FX_JOIN_FULL, 1));
  plan->memory_limit = 9000;
  plan->spill = spill_of(fake);
  plan->spill.dir = dir.data();
  plan->spill.prefix = prefix;
  mem_source_t sp = source_of(p, 700), sb = source_of(b, 311);

  // 2.
  fx_join_t *j = nullptr;
  REQUIRE(0 == fx_join_open(*plan, mem_src(sb), mem_src(sp), j));
  plan.reset();
  std::fill(dir.begin(), dir.end(), '\0');
  memset(prefix, 0, sizeof(prefix));

  // 3.
  fx_result_t r;
  int rc;
  size_t rows = 0;
  while (0 == (rc = fx_join_next(j, r)))
    rows += r.n;
  fx_join_close(j);
  CHECK(1 == rc);
  CHECK(expect(p, b, FX_JOIN_FULL, 1).size() == rows);
  CHECK(fake.gone.size() > 16);
  for (const auto &[path, bytes] : fake.gone)
    CHECK(0 == path.compare(0, start.size(), start));
  CHECK(0 == fake.live());
}

// Verify unmatched build rows that fill a batch exactly come as one batch,
// and that the call after it reports the end (ISSUE.md 8.7).
// 1. Make a build side of FX_BATCH_MAX rows that match nothing, as the probe
//    side is empty: with no null key, and with every key null, which fx gives
//    as it reads them.
// 2. Run a right and a full join: one batch of every row, and then the end,
//    twice.
// 3. Do the same with one row more: a second batch has that row alone.
TEST_CASE("join: a full batch of unmatched build rows") {
  for (bool null_keys : {false, true}) {
    for (uint32_t extra : {0u, 1u}) {
      for (fx_join_kind_t kind : {FX_JOIN_RIGHT, FX_JOIN_FULL}) {
        INFO("null keys ", null_keys, ", extra ", extra, ", kind ", kind);
        // 1.
        const uint32_t n = FX_BATCH_MAX + extra;
        data_t b;
        for (uint32_t r = 0; r < n; ++r) {
          b.k.push_back(static_cast<int32_t>(r));
          b.k2.push_back(0);
          b.v.push_back(r);
          if (null_keys)
            b.knull.push_back(r);
        }
        mem_source_t sp, sb = source_of(b, 3000);

        // 2. and 3.
        fx_join_t *j = nullptr;
        REQUIRE(0 ==
                fx_join_open(plan_of(kind, 1), mem_src(sb), mem_src(sp), j));
        std::vector<uint8_t> seen(n, 0);
        fx_result_t r;
        for (uint32_t want : {FX_BATCH_MAX, extra}) {
          if (0 == want)
            continue;
          REQUIRE(0 == fx_join_next(j, r));
          REQUIRE(want == r.n);
          uint32_t wrong = 0;
          for (uint32_t i = 0; i < r.n; ++i) {
            // The probe columns are null; the build's v is the row's number.
            for (size_t c = 0; c < 3; ++c)
              wrong += TY_VEC_NULL != r.cols[c].flags[i];
            wrong += null_keys != (0 != r.cols[3].flags[i]);
            ++seen[result_at<int64_t>(r.cols[5], i)];
          }
          CHECK(0 == wrong);
        }
        CHECK(std::vector<uint8_t>(n, 1) == seen);
        CHECK(1 == fx_join_next(j, r));
        CHECK(1 == fx_join_next(j, r));
        fx_join_close(j);
        CHECK(1 == sp.closed);
        CHECK(1 == sb.closed);
      }
    }
  }
}

// Verify a host can stop a join that has no spill, at each place fx asks it
// (ISSUE.md 7.12).
// 1. For each kind, run a join in memory and count the calls of check: one
//    for each batch read, and one for each partition as the table is made.
// 2. Stop at each of those calls in turn.
// 3. Confirm FX_ERR_INTERRUPTED, no call of check after it, that the join
//    allows only a close, and that both sources closed once.
TEST_CASE("join: a host that stops a join in memory") {
  const data_t p = make_data(900, 400, 11), b = make_data(800, 400, 29);
  for (fx_join_kind_t kind : KINDS) {
    // 1.
    fx_join_plan_t plan = plan_of(kind, 1);
    fake_spill_t whole;
    plan.cancel = cancel_of(whole);
    {
      mem_source_t sp = source_of(p, 100), sb = source_of(b, 100);
      std::vector<std::string> got;
      REQUIRE(0 == run(plan, sb, sp, got));
      CHECK(expect(p, b, kind, 1) == got);
    }
    // 9 and 8 batches, the end of each side, and 16 partitions; a right or a
    // full join looks at each partition again, for the rows with no match.
    const bool outer_build = FX_JOIN_RIGHT == kind || FX_JOIN_FULL == kind;
    CHECK(10 + 9 + (outer_build ? 32 : 16) == whole.checks);

    // 2.
    for (int at = 1; at <= whole.checks; ++at) {
      INFO("kind ", kind, ", stop at ", at);
      fake_spill_t fake;
      fake.stop_at = at;
      plan.cancel = cancel_of(fake);
      mem_source_t sp = source_of(p, 100), sb = source_of(b, 100);
      fx_join_t *j = nullptr;
      REQUIRE(0 == fx_join_open(plan, mem_src(sb), mem_src(sp), j));
      fx_result_t r;
      int rc;
      while (0 == (rc = fx_join_next(j, r))) {
      }

      // 3.
      CHECK(-1 == rc);
      CHECK(FX_ERR_INTERRUPTED == fx_errnum());
      CHECK(at == fake.checks);
      CHECK(-1 == fx_join_next(j, r));
      CHECK(FX_ERR_INVALID == fx_errnum());
      CHECK(at == fake.checks);
      fx_join_close(j);
      CHECK(1 == sp.closed);
      CHECK(1 == sb.closed);
    }
  }
}
