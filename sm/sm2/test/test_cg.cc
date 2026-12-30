/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_cg.cc -- the Column Store's column group (src/col/cg.cc,
 * ../COLSTORE.md §5, §6): what a column of a type adds to ty's chunk,
 * its keys, its collation and sm's errors. The format is ty's to test
 * (../../../ty/test/test_chunk.cc).
 */

#include "doctest.h"

#include "sm2.h"
#include "ty_vec.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace {

/* A column of type t, with no collation. */
sm2::cg_column_t column(const sm2::type_t &t) {
  return sm2::cg_column_t{&t, -1, nullptr};
}

/* The bytes of t's canonical text s, as a type function takes them. */
std::string payload(const sm2::type_t &t, std::string_view s) {
  std::string d;
  REQUIRE(t.in(s, -1, d) == 0);
  return d;
}

/* The datum of t's canonical text s, as a CG takes it: a varlena whole. */
std::string datum(const sm2::type_t &t, std::string_view s) {
  return t.len < 0 ? sm2::make_varlena(payload(t, s)) : payload(t, s);
}

/* The key of t's canonical text s. */
std::string key(const sm2::type_t &t, std::string_view s) {
  std::string k;
  REQUIRE(t.key_encode(payload(t, s), -1, nullptr, k) == 0);
  return k;
}

/* Values from datums, with nulls where null[i] is set. */
std::vector<sm2::cg_value_t> values(const std::vector<std::string> &d,
                                    const std::vector<uint8_t> &null = {}) {
  std::vector<sm2::cg_value_t> v;
  for (size_t i = 0; i < d.size(); i++) {
    v.push_back({d[i], i < null.size() && null[i]});
  }
  return v;
}

/* The length of the varlena at p, by its header; an annex pointer's. */
size_t varlena_size(const char *p) {
  if (*p == sm2::varlena_toast) {
    return sm2::annex_ptr_len;
  }
  if (*p & 1) {
    return static_cast<unsigned char>(*p) >> 1;
  }
  uint32_t header;
  memcpy(&header, p, 4);
  return header >> 2;
}

/* Value k of a CG's arrays, of type t, through the bytes they hold. */
std::string_view vec_value(const sm2::cg_vec_t &vec, const sm2::type_t &t,
                           uint32_t k) {
  if (t.len < 0) {
    const char *p = static_cast<const char *const *>(vec.values)[k];
    return {p, varlena_size(p)};
  }
  return {static_cast<const char *>(vec.values) + size_t(k) * t.len,
          static_cast<size_t>(t.len)};
}

/*
 * Check a CG's arrays against the values it was built from.
 * 1. The flags: none if no row is null, else ty's null bit alone.
 * 2. The values, by the codes if there are any, each below dict_n.
 * 3. A null row's value can be read: zero bytes, or an empty varlena.
 * 4. The alignment: 8 of a fixed type's array, 4 of a long varlena.
 */
void check_vec(const sm2::cg_t *cg, const sm2::type_t &t,
               const std::vector<sm2::cg_value_t> &v) {
  sm2::cg_vec_t vec;
  sm2::cg_vec(cg, vec);
  REQUIRE(vec.n == v.size());
  // 1. The flags.
  bool any = false;
  for (const sm2::cg_value_t &x : v) {
    any = any || x.isnull;
  }
  REQUIRE((nullptr != vec.flags) == any);
  REQUIRE((nullptr != vec.codes) == (0 != vec.dict_n));
  // The first row of each fault, n if there is none: one assertion each.
  uint32_t flag = vec.n, code = vec.n, value = vec.n, null = vec.n,
           align = vec.n;
  for (uint32_t i = 0; i < vec.n; i++) {
    if (any && vec.flags[i] != (v[i].isnull ? TY_VEC_NULL : 0)) {
      flag = std::min(flag, i);
    }
    // 2. The values.
    if (vec.codes && vec.codes[i] >= vec.dict_n) {
      code = std::min(code, i);
      continue;
    }
    const std::string_view d = vec_value(vec, t, vec.codes ? vec.codes[i] : i);
    if (!v[i].isnull) {
      if (d != v[i].datum) {
        value = std::min(value, i);
      }
    } else if (!vec.codes && d != (t.len < 0 ? sm2::make_varlena("")
                                             : std::string(t.len, '\0'))) {
      // 3. A null row's.
      null = std::min(null, i);
    }
    // 4. The alignment.
    if (t.len < 0 && 0 == (d[0] & 1) &&
        reinterpret_cast<uintptr_t>(d.data()) % 4 != 0) {
      align = std::min(align, i);
    }
  }
  REQUIRE(flag == vec.n);
  REQUIRE(code == vec.n);
  REQUIRE(value == vec.n);
  REQUIRE(null == vec.n);
  REQUIRE(align == vec.n);
  if (t.len > 0 && vec.n > 0) {
    REQUIRE(reinterpret_cast<uintptr_t>(vec.values) % 8 == 0);
  }
}

/* Build a CG, open it, and check every row reads back. */
sm2::cg_built_t round_trip(const sm2::cg_column_t &col,
                           const std::vector<sm2::cg_value_t> &v) {
  sm2::cg_built_t b;
  REQUIRE(sm2::cg_build(col, v, b) == 0);
  sm2::cg_t *cg = nullptr;
  REQUIRE(sm2::cg_open(b.file, col.type, cg) == 0);
  check_vec(cg, *col.type, v);
  REQUIRE(sm2::cg_rows(cg) == v.size());
  // The first row that does not read back: one assertion a CG.
  uint32_t bad = sm2::cg_rows(cg);
  for (uint32_t i = 0; i < v.size(); i++) {
    std::string_view d;
    int r = sm2::cg_get(cg, i, d);
    if (v[i].isnull ? r != 1 : r != 0 || d != v[i].datum) {
      bad = std::min(bad, i);
    }
  }
  CHECK(bad == v.size());
  sm2::cg_close(cg);
  return b;
}

/* An equality bound on key k. */
sm2::cg_bound_t eq(const std::string &k) {
  sm2::cg_bound_t b;
  b.has_lo = b.has_hi = true;
  b.lo = b.hi = k;
  return b;
}

} // namespace

// Verify that a changed byte of a CG file is found by its CRC32C.
// 1. Build a CG.
// 2. Change one byte of its body; opening fails with SM_ERR_CORRUPT.
TEST_CASE("a CG file with a changed byte is corrupt") {
  // 1. Build.
  std::vector<std::string> d = {datum(sm2::type_int4, "1"),
                                datum(sm2::type_int4, "7")};
  sm2::cg_built_t b;
  REQUIRE(sm2::cg_build(column(sm2::type_int4), values(d), b) == 0);
  // 2. Change a byte.
  b.file[0] = static_cast<char>(b.file[0] ^ 0x40);
  sm2::cg_t *cg = nullptr;
  CHECK(sm2::cg_open(b.file, &sm2::type_int4, cg) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
}

// Verify the zonemap: min and max, NaN and infinity, cut min and max.
// 1. float8 with NaN and both infinities: min and max are finite.
// 2. Long keys are cut at 32 bytes, with the cut flags.
// 3. The statistics round trip through their encoding.
TEST_CASE("a CG's zonemap keeps NaN and infinity in flags") {
  // 1. Floats.
  std::vector<std::string> f = {
      datum(sm2::type_float8, "2.5"), datum(sm2::type_float8, "NaN"),
      datum(sm2::type_float8, "-Infinity"), datum(sm2::type_float8, "-1"),
      datum(sm2::type_float8, "Infinity")};
  sm2::cg_built_t b = round_trip(column(sm2::type_float8), values(f));
  CHECK(b.stats.has_nan);
  CHECK(b.stats.has_pos_inf);
  CHECK(b.stats.has_neg_inf);
  CHECK(b.stats.min == key(sm2::type_float8, "-1"));
  CHECK(b.stats.max == key(sm2::type_float8, "2.5"));
  // 2. Long keys.
  std::vector<std::string> t = {datum(sm2::type_text, std::string(100, 'a')),
                                datum(sm2::type_text, std::string(100, 'b'))};
  b = round_trip(column(sm2::type_text), values(t));
  CHECK(b.stats.min_cut);
  CHECK(b.stats.max_cut);
  CHECK(b.stats.min.size() == sm2::cg_minmax_max);
  // 3. The encoding.
  std::string bytes;
  REQUIRE(sm2::cg_stats_encode(b.stats, bytes) == 0);
  std::string_view in = bytes;
  sm2::cg_stats_t st;
  REQUIRE(sm2::cg_stats_decode(in, st) == 0);
  CHECK(in.empty());
  CHECK(st.min == b.stats.min);
  CHECK(st.max_cut == b.stats.max_cut);
  CHECK(st.rows == 2);
}

// Verify the pruning test on ranges, equality, IN and nulls.
// 1. A CG of int4 10 to 20: ranges inside and outside it.
// 2. Equality: the exact set rules out a value in range.
// 3. IS NULL and IS NOT NULL.
// 4. A float CG with +Infinity is not skipped for x > 1e300.
TEST_CASE("pruning skips only CGs that cannot match") {
  auto k = [](int v) { return key(sm2::type_int4, std::to_string(v)); };
  // 1. Values 10, 12, ..., 20.
  std::vector<std::string> d;
  for (int v = 10; v <= 20; v += 2) {
    d.push_back(datum(sm2::type_int4, std::to_string(v)));
  }
  sm2::cg_column_t col = column(sm2::type_int4);
  sm2::cg_built_t b;
  REQUIRE(sm2::cg_build(col, values(d), b) == 0);
  sm2::cg_bound_t gt;
  gt.has_lo = true;
  gt.lo_incl = false;
  gt.lo = k(20);
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter, gt));
  gt.lo = k(19);
  CHECK(sm2::cg_may_match(col, b.stats, b.filter, gt));
  sm2::cg_bound_t lt;
  lt.has_hi = true;
  lt.hi_incl = false;
  lt.hi = k(10);
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter, lt));
  // 2. Equality: 13 is in range, but not in the set.
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter, eq(k(13))));
  CHECK(sm2::cg_may_match(col, b.stats, b.filter, eq(k(14))));
  sm2::cg_bound_t in;
  in.has_in = true;
  in.in = {k(3), k(13)};
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter, in));
  in.in.push_back(k(16));
  CHECK(sm2::cg_may_match(col, b.stats, b.filter, in));
  // 3. Nulls.
  sm2::cg_bound_t isnull;
  isnull.is_null = true;
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter, isnull));
  sm2::cg_built_t allnull;
  std::vector<std::string> nd = {"", ""};
  REQUIRE(sm2::cg_build(col, values(nd, {true, true}), allnull) == 0);
  CHECK(sm2::cg_may_match(col, allnull.stats, allnull.filter, isnull));
  sm2::cg_bound_t notnull;
  notnull.not_null = true;
  CHECK_FALSE(sm2::cg_may_match(col, allnull.stats, allnull.filter, notnull));
  // 4. Infinity above every finite value.
  sm2::cg_column_t fcol = column(sm2::type_float8);
  std::vector<std::string> f = {datum(sm2::type_float8, "1"),
                                datum(sm2::type_float8, "Infinity")};
  sm2::cg_built_t fb;
  REQUIRE(sm2::cg_build(fcol, values(f), fb) == 0);
  sm2::cg_bound_t big;
  big.has_lo = true;
  big.lo_incl = false;
  big.lo = key(sm2::type_float8, "1e+300");
  CHECK(sm2::cg_may_match(fcol, fb.stats, fb.filter, big));
}

// Verify that a string CG takes 'NaN' and the infinities as text, not
// as special values that sort outside min and max.
// 1. A text CG of 'NaN' and 'zebra': no flag; its max is 'zebra',
//    so x > 'p' may match.
// 2. A text CG of '!' and '-Infinity': no flag; its min is '!', so
//    x < '#' may match.
// 3. Each string type's CG of 'Infinity': no flag; x = 'Infinity'
//    may match.
TEST_CASE("a string CG takes NaN and infinity as text") {
  // 1. 'NaN' sorts below 'zebra'.
  sm2::cg_column_t col = column(sm2::type_text);
  std::vector<std::string> d = {datum(sm2::type_text, "NaN"),
                                datum(sm2::type_text, "zebra")};
  sm2::cg_built_t b = round_trip(col, values(d));
  CHECK_FALSE(b.stats.has_nan);
  CHECK(b.stats.min == key(sm2::type_text, "NaN"));
  CHECK(b.stats.max == key(sm2::type_text, "zebra"));
  sm2::cg_bound_t gt;
  gt.has_lo = true;
  gt.lo_incl = false;
  gt.lo = key(sm2::type_text, "p");
  CHECK(sm2::cg_may_match(col, b.stats, b.filter, gt));
  // 2. '-Infinity' sorts above '!'.
  d = {datum(sm2::type_text, "!"), datum(sm2::type_text, "-Infinity")};
  b = round_trip(col, values(d));
  CHECK_FALSE(b.stats.has_neg_inf);
  CHECK(b.stats.min == key(sm2::type_text, "!"));
  sm2::cg_bound_t lt;
  lt.has_hi = true;
  lt.hi_incl = false;
  lt.hi = key(sm2::type_text, "#");
  CHECK(sm2::cg_may_match(col, b.stats, b.filter, lt));
  // 3. Every string type.
  for (const sm2::type_t *t : {&sm2::type_text, &sm2::type_varchar,
                               &sm2::type_bpchar, &sm2::type_name}) {
    sm2::cg_column_t c = column(*t);
    b = round_trip(c, values({datum(*t, "Infinity")}));
    CHECK_FALSE(b.stats.has_pos_inf);
    CHECK(sm2::cg_may_match(c, b.stats, b.filter, eq(key(*t, "Infinity"))));
  }
}

// Verify that a bpchar CG's filter matches a padded value by its key,
// which leaves out its trailing spaces.
// 1. Build a bpchar CG of "b" and of "a" padded to 2,000 bytes.
// 2. An equality on "a" may match, as the padded value is "a".
// 3. An equality on "c", outside min and max, may not.
TEST_CASE("a bpchar CG's filter matches a padded value") {
  // 1. The CG.
  sm2::cg_column_t col = column(sm2::type_bpchar);
  std::vector<std::string> d = {
      datum(sm2::type_bpchar, "b"),
      datum(sm2::type_bpchar, "a" + std::string(1999, ' '))};
  sm2::cg_built_t b;
  REQUIRE(sm2::cg_build(col, values(d), b) == 0);
  auto eq = [&](std::string_view s) {
    sm2::cg_bound_t x;
    x.not_null = x.has_in = true;
    x.in = {key(sm2::type_bpchar, s)};
    return x;
  };
  // 2. "a" may match.
  CHECK(sm2::cg_may_match(col, b.stats, b.filter, eq("a")));
  // 3. "c" may not.
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter, eq("c")));
}

// Verify that a CG of another version of its column's collation is
// not pruned by its values: their keys may sort otherwise now.
// 1. Build a text CG of "b" and "c" under an ICU collation.
// 2. With the version it was built with, = 'a' and > 'x' skip it.
// 3. With another version recorded, neither skips it; IS NULL still
//    does, as the CG holds no null.
TEST_CASE("a CG of another collation version is not pruned by value") {
  // 1. The CG.
  sm2::collation_t *coll = nullptr;
  REQUIRE_MESSAGE(sm2::collation_open("en-US", true, "", coll) == 0,
                  sm1::errmsg());
  sm2::cg_column_t col{&sm2::type_text, -1, coll};
  sm2::cg_built_t b;
  REQUIRE(sm2::cg_build(
              col,
              values({datum(sm2::type_text, "b"), datum(sm2::type_text, "c")}),
              b) == 0);
  REQUIRE(b.stats.key_version == sm2::collation_version(coll));
  auto k = [&](std::string_view s) {
    std::string out;
    REQUIRE(sm2::type_text.key_encode(payload(sm2::type_text, s), -1, coll,
                                      out) == 0);
    return out;
  };
  sm2::cg_bound_t eq, above, null;
  eq.not_null = eq.has_in = true;
  eq.in = {k("a")};
  above.not_null = above.has_lo = true;
  above.lo = k("x");
  null.is_null = true;
  // 2. The same version.
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter, eq));
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter, above));
  // 3. Another version.
  sm2::cg_stats_t old = b.stats;
  old.key_version = "0.0-old";
  CHECK(sm2::cg_may_match(col, old, b.filter, eq));
  CHECK(sm2::cg_may_match(col, old, b.filter, above));
  CHECK_FALSE(sm2::cg_may_match(col, old, b.filter, null));
  sm2::collation_close(coll);
}

namespace {

/* A CG file's encoding, from its tail (../COLSTORE.md §5.3). */
int encoding_of(const std::string &file) {
  return static_cast<unsigned char>(file[file.size() - 38 + 8]);
}

/* A filter's kind, its first byte: 1 an exact set, 2 a bloom filter. */
int filter_kind(const std::string &filter) {
  return static_cast<unsigned char>(filter[0]);
}

/* An equality on key k. */
sm2::cg_bound_t equal_to(std::string k) {
  sm2::cg_bound_t b;
  b.not_null = b.has_in = true;
  b.in = {std::move(k)};
  return b;
}

} // namespace

namespace {

/* The types of a column, with a typmod each takes. */
struct col_type_t {
  const sm2::type_t *type;
  int32_t typmod;
};
constexpr int32_t dec_typmod = ((15 << 16) | 2) + 4;
const std::vector<col_type_t> all_types = {{&sm2::type_bool, -1},
                                           {&sm2::type_int2, -1},
                                           {&sm2::type_int4, -1},
                                           {&sm2::type_int8, -1},
                                           {&sm2::type_float4, -1},
                                           {&sm2::type_float8, -1},
                                           {&sm2::type_text, -1},
                                           {&sm2::type_varchar, -1},
                                           {&sm2::type_bytea, -1},
                                           {&sm2::type_date, -1},
                                           {&sm2::type_time, -1},
                                           {&sm2::type_timestamp, -1},
                                           {&sm2::type_timestamptz, -1},
                                           {&sm2::type_interval, -1},
                                           {&sm2::type_uuid, -1},
                                           {&sm2::type_decimal64, dec_typmod},
                                           {&sm2::type_decimal128, dec_typmod},
                                           {&sm2::type_bpchar, -1},
                                           {&sm2::type_name, -1}};

/* The datum of type t for the number v: equal numbers give equal datums. */
std::string datum_of(const sm2::type_t &t, uint32_t v) {
  if (t.len < 0) {
    // Lengths on both sides of the short header's 126 bytes.
    return sm2::make_varlena(std::string(v % 140, char('a' + v % 26)) +
                             std::to_string(v));
  }
  if (&t == &sm2::type_bool) {
    return std::string(1, char(v & 1));
  }
  if (&t == &sm2::type_decimal64) {
    const int64_t x = (int64_t(v) << 5) | 2;
    return {reinterpret_cast<const char *>(&x), 8};
  }
  if (&t == &sm2::type_decimal128) {
    const __int128 x = (__int128(v) << 6) | 2;
    return {reinterpret_cast<const char *>(&x), 16};
  }
  if (&t == &sm2::type_float4) {
    const float x = float(v);
    return {reinterpret_cast<const char *>(&x), 4};
  }
  if (&t == &sm2::type_float8) {
    const double x = v;
    return {reinterpret_cast<const char *>(&x), 8};
  }
  if (&t == &sm2::type_name) {
    std::string d = "n" + std::to_string(v);
    d.resize(64, '\0');
    return d;
  }
  // An integer's bytes, a date's and a time's are the number's; an
  // interval's and a uuid's are of the number twice.
  std::string d(t.len, '\0');
  for (size_t at = 0; at < d.size(); at += 8) {
    const uint64_t x = v;
    memcpy(&d[at], &x, std::min<size_t>(8, d.size() - at));
  }
  return d;
}

} // namespace

// Verify that every type reads back in every encoding, as arrays and row by
// row, with no null, some and all.
// 1. Each type, at sizes around a byte and a vector, and a large one.
// 2. Values of few kinds, so a dictionary where it is smaller; of many, so
//    plain; and rising, so delta of the integers.
// 3. No null, every seventh row, all but one, and all; a null row first.
TEST_CASE("a CG of each type reads back as arrays") {
  std::set<int> encodings;
  for (const col_type_t &ct : all_types) {
    sm2::cg_column_t col{ct.type, ct.typmod, nullptr};
    // 1. The sizes.
    for (uint32_t n : {0u, 1u, 2u, 7u, 8u, 9u, 17u, 1000u}) {
      for (int kind = 0; kind < 3; kind++) {
        // 2. The values.
        std::vector<std::string> d;
        for (uint32_t i = 0; i < n; i++) {
          d.push_back(datum_of(*ct.type, 0 == kind   ? i * 7 % 3
                                         : 1 == kind ? i * 7919 % 10007
                                                     : i));
        }
        // 3. The nulls.
        for (int nulls = 0; nulls < 4; nulls++) {
          std::vector<uint8_t> null;
          for (uint32_t i = 0; i < n; i++) {
            null.push_back(1 == nulls   ? i % 7 == 0
                           : 2 == nulls ? i != n / 2
                                        : 3 == nulls);
          }
          CAPTURE(ct.type->name);
          CAPTURE(n);
          CAPTURE(kind);
          CAPTURE(nulls);
          sm2::cg_built_t b = round_trip(col, values(d, null));
          encodings.insert(encoding_of(b.file));
        }
      }
    }
  }
  CHECK(encodings == std::set<int>{1, 2, 3});
}

// Verify that under a non-deterministic, case-insensitive collation an
// equality matches a value of another case, in an exact set and in a
// bloom filter (../COLSTORE.md §6.3).
// 1. A CG of "Apple" alone: an exact set; = 'apple' may match.
// 2. A CG of 600 values "Name0000" and on: a bloom filter; = 'name0300'
//    and = 'NAME0599' may match.
// 3. = 'name9999' is in neither CG's filter.
TEST_CASE("a non-deterministic collation's filter matches another case") {
  sm2::collation_t *ci = nullptr;
  REQUIRE_MESSAGE(sm2::collation_open("und-u-ks-level2", false, "", ci) == 0,
                  sm1::errmsg());
  sm2::cg_column_t col{&sm2::type_text, -1, ci};
  auto k = [&](std::string_view s) {
    std::string out;
    REQUIRE(sm2::type_text.key_encode(payload(sm2::type_text, s), -1, ci,
                                      out) == 0);
    return out;
  };
  // 1. The exact set.
  sm2::cg_built_t one;
  REQUIRE(sm2::cg_build(col, values({datum(sm2::type_text, "Apple")}), one) ==
          0);
  REQUIRE(filter_kind(one.filter) == 1);
  CHECK(sm2::cg_may_match(col, one.stats, one.filter, equal_to(k("apple"))));
  // 2. The bloom filter.
  std::vector<std::string> d;
  for (int i = 0; i < 600; i++) {
    char name[16];
    snprintf(name, sizeof(name), "Name%04d", i);
    d.push_back(datum(sm2::type_text, name));
  }
  sm2::cg_built_t many;
  REQUIRE(sm2::cg_build(col, values(d), many) == 0);
  REQUIRE(filter_kind(many.filter) == 2);
  CHECK(
      sm2::cg_may_match(col, many.stats, many.filter, equal_to(k("name0300"))));
  CHECK(
      sm2::cg_may_match(col, many.stats, many.filter, equal_to(k("NAME0599"))));
  // 3. Absent.
  CHECK_FALSE(
      sm2::cg_may_match(col, one.stats, one.filter, equal_to(k("name9999"))));
  sm2::collation_close(ci);
}

namespace {

/* A text of n bytes that begins with head, then repeats fill. */
std::string long_text(const std::string &head, size_t n, char fill) {
  std::string t = head;
  t.resize(n, fill);
  return t;
}

/*
 * The value of an annexed text t for a CG: its annex pointer, and its
 * key and hash from cg_annex_key; key is kept in keep.
 */
sm2::cg_value_t annexed(const std::string &t, const std::string &ptr,
                        std::string &keep) {
  uint64_t hash = 0;
  REQUIRE(sm2::cg_annex_key(column(sm2::type_text), t, keep, hash) == 0);
  return {ptr, false, keep, hash};
}

} // namespace

// Verify a CG of short texts and annex pointers: plain, a bloom filter
// of the whole keys' hashes, sorted false, and a cut max that prunes
// right (../../COLANNEX_PLAN.md §7).
// 1. Rows: "apple"; L1, "m" then 3,000 bytes, annexed; a null;
//    "zebra"; L2, "zz" then 3,000 bytes, annexed.
// 2. The CG reads back, each annex pointer as it was given.
// 3. Plain encoding, a bloom filter, sorted false, 4 distinct; min is
//    "apple", whole; max is L2's key, cut.
// 4. = L1 and = L2 by their whole keys may match; = "absent" does not.
// 5. A lower bound at L2's whole key may match; one past its cut key
//    does not.
TEST_CASE("a CG with annex pointers prunes by their keys") {
  const std::string l1 = long_text("m", 3000, 'q');
  const std::string l2 = long_text("zz", 3000, 'a');
  const std::string p1 = sm2::make_annex_ptr({3000, 9, 7, 0, 0});
  const std::string p2 = sm2::make_annex_ptr({3000, 9, 7, 0, 3004});
  // 1. The rows.
  std::string k1, k2;
  std::string apple = datum(sm2::type_text, "apple");
  std::string zebra = datum(sm2::type_text, "zebra");
  std::vector<sm2::cg_value_t> v = {
      {apple}, annexed(l1, p1, k1), {"", true}, {zebra}, annexed(l2, p2, k2)};
  CHECK(k1.size() == sm2::cg_minmax_max);
  // 2. Back.
  sm2::cg_built_t b = round_trip(column(sm2::type_text), v);
  // 3. Its form and statistics.
  CHECK(encoding_of(b.file) == 1);
  CHECK(filter_kind(b.filter) == 2);
  CHECK_FALSE(b.stats.sorted);
  CHECK(b.stats.distinct == 4);
  CHECK(b.stats.nulls == 1);
  CHECK(b.stats.min == key(sm2::type_text, "apple"));
  CHECK_FALSE(b.stats.min_cut);
  CHECK(b.stats.max == k2);
  CHECK(b.stats.max_cut);
  // 4. Equality.
  const sm2::cg_column_t col = column(sm2::type_text);
  CHECK(sm2::cg_may_match(col, b.stats, b.filter,
                          equal_to(key(sm2::type_text, l1))));
  CHECK(sm2::cg_may_match(col, b.stats, b.filter,
                          equal_to(key(sm2::type_text, l2))));
  CHECK(sm2::cg_may_match(col, b.stats, b.filter,
                          equal_to(key(sm2::type_text, "apple"))));
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter,
                                equal_to(key(sm2::type_text, "absent"))));
  // 5. Ranges past the cut max.
  sm2::cg_bound_t lo;
  lo.not_null = lo.has_lo = true;
  lo.lo = key(sm2::type_text, l2);
  CHECK(sm2::cg_may_match(col, b.stats, b.filter, lo));
  lo.lo = key(sm2::type_text, std::string(40, 'z'));
  CHECK_FALSE(sm2::cg_may_match(col, b.stats, b.filter, lo));
}

// Verify a CG refuses a pointer that is not an annex pointer with its
// key, with sm's error.
// 1. A row TOAST pointer: SM_ERR_INVALID.
// 2. An annex pointer with no key: SM_ERR_INVALID.
TEST_CASE("a CG refuses a pointer that is not an annex pointer") {
  const sm2::cg_column_t col = column(sm2::type_text);
  sm2::cg_built_t b;
  // 1. A row TOAST pointer.
  std::string t = sm2::make_toast_ptr({3000, 9, 42});
  CHECK(sm2::cg_build(col, std::vector<sm2::cg_value_t>{{t}}, b) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  // 2. No key.
  std::string p = sm2::make_annex_ptr({3000, 9, 7, 0, 0});
  CHECK(sm2::cg_build(col, std::vector<sm2::cg_value_t>{{p}}, b) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

namespace {

/* Open the file of a built CG; the caller closes it. */
sm2::cg_t *open_built(const sm2::cg_column_t &col, const sm2::cg_built_t &b) {
  sm2::cg_t *cg = nullptr;
  REQUIRE_MESSAGE(sm2::cg_open(b.file, col.type, cg) == 0, sm1::errmsg());
  return cg;
}

/* The ranges as "lo-hi" texts, in order. */
std::string show(const std::vector<sm2::cg_code_range_t> &r) {
  std::string s;
  for (const sm2::cg_code_range_t &x : r) {
    s += std::to_string(x.lo) + "-" + std::to_string(x.hi) + " ";
  }
  return s;
}

} // namespace

// Verify a bound is a run of codes of a dictionary CG, found by key.
// 1. A text CG of 300 rows cycling "a", "b", "c", "d": a dictionary
//    of four, in key order, codes 0 to 3.
// 2. An equality is one code; an IN is its codes, joined where they touch.
// 3. A range is a run; a value that is not in the dictionary is no code,
//    though it is between two that are.
// 4. Keys of another version of the order cannot be searched.
// 5. IS NULL cannot be said, and a CG with no dictionary is not asked.
TEST_CASE("a bound is a run of the codes of a dictionary") {
  auto k = [](const char *s) { return key(sm2::type_text, s); };
  // 1. The CG.
  std::vector<std::string> d;
  const char *const names[] = {"c", "a", "d", "b"};
  for (int i = 0; i < 300; i++) {
    d.push_back(datum(sm2::type_text, names[i % 4]));
  }
  sm2::cg_column_t col = column(sm2::type_text);
  sm2::cg_built_t b;
  REQUIRE(sm2::cg_build(col, values(d), b) == 0);
  sm2::cg_t *cg = open_built(col, b);
  sm2::cg_vec_t v;
  sm2::cg_vec(cg, v);
  REQUIRE(4 == v.dict_n);
  std::vector<sm2::cg_code_range_t> r;
  // 2. An equality, and a set.
  CHECK(1 == sm2::cg_code_ranges(col, b.stats, cg, eq(k("b")), r));
  CHECK("1-2 " == show(r));
  sm2::cg_bound_t in;
  in.has_in = true;
  in.in = {k("c"), k("b"), k("a"), k("zz")};
  CHECK(1 == sm2::cg_code_ranges(col, b.stats, cg, in, r));
  CHECK("0-3 " == show(r));
  in.in = {k("a"), k("c")};
  CHECK(1 == sm2::cg_code_ranges(col, b.stats, cg, in, r));
  CHECK("0-1 2-3 " == show(r));
  // 3. Ranges.
  sm2::cg_bound_t range;
  range.has_lo = true;
  range.lo_incl = false;
  range.lo = k("a");
  range.has_hi = true;
  range.hi_incl = true;
  range.hi = k("c");
  CHECK(1 == sm2::cg_code_ranges(col, b.stats, cg, range, r));
  CHECK("1-3 " == show(r));
  CHECK(1 == sm2::cg_code_ranges(col, b.stats, cg, eq(k("bb")), r));
  CHECK(r.empty());
  range.lo = k("d");
  CHECK(1 == sm2::cg_code_ranges(col, b.stats, cg, range, r));
  CHECK(r.empty());
  // 4. Keys of another version of the order say nothing.
  sm2::cg_stats_t other = b.stats;
  other.key_version = "another";
  CHECK(0 == sm2::cg_code_ranges(col, other, cg, eq(k("b")), r));
  // 5. IS NULL, and a plain CG.
  sm2::cg_bound_t isnull;
  isnull.is_null = true;
  CHECK(0 == sm2::cg_code_ranges(col, b.stats, cg, isnull, r));
  sm2::cg_close(cg);
  std::vector<std::string> u;
  for (int i = 0; i < 20; i++) {
    u.push_back(datum(sm2::type_text, "unique" + std::to_string(1000 + i)));
  }
  sm2::cg_built_t p;
  REQUIRE(sm2::cg_build(col, values(u), p) == 0);
  cg = open_built(col, p);
  CHECK(0 == sm2::cg_code_ranges(col, p.stats, cg, eq(k("unique1005")), r));
  sm2::cg_close(cg);
}

// Verify the values of one key are one run under a case-insensitive
// collation, where "a" and "A" are two values and one key.
// 1. A CG of 300 rows cycling "a", "A", "b": a dictionary of three.
// 2. = 'a' is two codes, and = 'b' one.
TEST_CASE("values of one key are a run of codes") {
  sm2::collation_t *ci = nullptr;
  REQUIRE_MESSAGE(sm2::collation_open("und-u-ks-level2", false, "", ci) == 0,
                  sm1::errmsg());
  sm2::cg_column_t col{&sm2::type_text, -1, ci};
  auto k = [&](std::string_view s) {
    std::string out;
    REQUIRE(sm2::type_text.key_encode(payload(sm2::type_text, s), -1, ci,
                                      out) == 0);
    return out;
  };
  // 1. The CG.
  std::vector<std::string> d;
  const char *const names[] = {"a", "A", "b"};
  for (int i = 0; i < 300; i++) {
    d.push_back(datum(sm2::type_text, names[i % 3]));
  }
  sm2::cg_built_t b;
  REQUIRE(sm2::cg_build(col, values(d), b) == 0);
  sm2::cg_t *cg = open_built(col, b);
  sm2::cg_vec_t v;
  sm2::cg_vec(cg, v);
  REQUIRE(3 == v.dict_n);
  // 2. One run for two values.
  std::vector<sm2::cg_code_range_t> r;
  CHECK(1 == sm2::cg_code_ranges(col, b.stats, cg, eq(k("a")), r));
  CHECK("0-2 " == show(r));
  CHECK(1 == sm2::cg_code_ranges(col, b.stats, cg, eq(k("B")), r));
  CHECK("2-3 " == show(r));
  sm2::cg_close(cg);
  sm2::collation_close(ci);
}
