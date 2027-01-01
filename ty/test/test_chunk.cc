/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * Tests of the chunk (include/ty_chunk.h): encodings, the format, the
 * zonemap, the filter, and the pruning test. ty has no key of a value,
 * so the test makes its own, as a host does.
 */
#include <zstd.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "crc.h"
#include "doctest.h"
#include "ty_chunk.h"
#include "ty_hll.h"
#include "ty_vec.h"

namespace {

/* A type of the test's: what a chunk is told, and how its keys are made. */
struct type_t {
  const char *name;
  ty_chunk_type_t chunk;
  char kind; /* 'i' integer, 'f' float8, 't' text, 'b' other fixed bytes */
};

const type_t type_int2{"int2", {2, true}, 'i'};
const type_t type_int4{"int4", {4, true}, 'i'};
const type_t type_int8{"int8", {8, true}, 'i'};
const type_t type_float8{"float8", {8, false}, 'f'};
const type_t type_text{"text", {-1, false}, 't'};
const type_t type_w1{"w1", {1, false}, 'b'};
const type_t type_w4{"w4", {4, false}, 'b'};
const type_t type_w16{"w16", {16, false}, 'b'};
const type_t type_w64{"w64", {64, false}, 'b'};

/* Append v's 8 bytes to out, the highest first, so memcmp orders them. */
void put_key64(std::string &out, uint64_t v) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    out.push_back(static_cast<char>(v >> shift));
  }
}

/*
 * The key of value v of the type ctx: a ty_chunk_key_fn. An integer's sign
 * is flipped; a float's bits order as its values, NaN last; a text ends
 * with two zero bytes, a zero byte in it escaped; other bytes are as they
 * are.
 */
int make_key(const void *ctx, std::string_view v, std::string &k) {
  const type_t &t = *static_cast<const type_t *>(ctx);
  if ('i' == t.kind) {
    int64_t x = 0;
    if (2 == v.size()) {
      int16_t y;
      memcpy(&y, v.data(), 2);
      x = y;
    } else if (4 == v.size()) {
      int32_t y;
      memcpy(&y, v.data(), 4);
      x = y;
    } else {
      memcpy(&x, v.data(), 8);
    }
    put_key64(k, static_cast<uint64_t>(x) ^ (uint64_t(1) << 63));
  } else if ('f' == t.kind) {
    double d;
    memcpy(&d, v.data(), 8);
    uint64_t x;
    memcpy(&x, &d, 8);
    if (d != d) {
      x = ~uint64_t(0);
    } else {
      x = (x >> 63) ? ~x : x | (uint64_t(1) << 63);
    }
    put_key64(k, x);
  } else if ('t' == t.kind) {
    for (char c : v) {
      k.push_back(c);
      if ('\0' == c) {
        k.push_back('\xff');
      }
    }
    k.append(2, '\0');
  } else {
    k.append(v);
  }
  return 0;
}

/* The key of the double d. */
std::string float_key(double d) {
  std::string k;
  make_key(&type_float8, {reinterpret_cast<const char *>(&d), 8}, k);
  return k;
}

/* What ty is told of a column of type t. */
ty_chunk_desc_t column(const type_t &t) {
  static const std::string nan =
      float_key(std::numeric_limits<double>::quiet_NaN());
  static const std::string pos =
      float_key(std::numeric_limits<double>::infinity());
  static const std::string neg =
      float_key(-std::numeric_limits<double>::infinity());
  ty_chunk_desc_t d = {t.chunk, make_key, &t, {}, {}, {}, {}};
  if ('f' == t.kind) {
    d.nan = nan;
    d.pos_inf = pos;
    d.neg_inf = neg;
  }
  return d;
}

/* The bytes of the value of text s, with no varlena header. */
std::string payload(const type_t &t, std::string_view s) {
  if ('t' == t.kind) {
    return std::string(s);
  }
  const std::string text(s);
  if ('f' == t.kind) {
    const double d = std::stod(text);
    return {reinterpret_cast<const char *>(&d), 8};
  }
  const int64_t x = std::stoll(text);
  return {reinterpret_cast<const char *>(&x), size_t(t.chunk.len)};
}

/* A varlena of d, in its shortest form, on a little-endian machine. */
std::string make_varlena(std::string_view d) {
  std::string v;
  if (d.size() + 1 <= 127) {
    v.push_back(static_cast<char>(((d.size() + 1) << 1) | 1));
  } else {
    const uint32_t h = static_cast<uint32_t>(d.size() + 4) << 2;
    v.append(reinterpret_cast<const char *>(&h), 4);
  }
  v.append(d);
  return v;
}

/* The datum of text s, as a chunk takes it: a varlena whole. */
std::string datum(const type_t &t, std::string_view s) {
  return t.chunk.len < 0 ? make_varlena(payload(t, s)) : payload(t, s);
}

/* The key of text s. */
std::string key(const type_t &t, std::string_view s) {
  std::string k;
  make_key(&t, payload(t, s), k);
  return k;
}

/* A pointer varlena of the tag and length, filled with n. */
std::string pointer(uint8_t tag, size_t len, uint8_t n) {
  std::string p(len, static_cast<char>(n));
  p[0] = TY_CHUNK_PTR_MARK;
  p[1] = static_cast<char>(tag);
  return p;
}

/* Values from datums, with nulls where null[i] is set. */
std::vector<ty_chunk_value_t> values(const std::vector<std::string> &d,
                                     const std::vector<uint8_t> &null = {}) {
  std::vector<ty_chunk_value_t> v;
  for (size_t i = 0; i < d.size(); i++) {
    v.push_back({d[i], i < null.size() && null[i], {}, 0});
  }
  return v;
}

/* The length of the varlena at p, by its header; an external pointer's. */
size_t varlena_size(const char *p) {
  if (*p == TY_CHUNK_PTR_MARK) {
    return TY_CHUNK_EXT_LEN;
  }
  if (*p & 1) {
    return static_cast<unsigned char>(*p) >> 1;
  }
  uint32_t header;
  memcpy(&header, p, 4);
  return header >> 2;
}

/* Value k of a chunk's arrays, of type t, through the bytes they hold. */
std::string_view vec_value(const ty_chunk_vec_t &vec, const ty_chunk_type_t &t,
                           uint32_t k) {
  if (t.len < 0) {
    const char *p = static_cast<const char *const *>(vec.values)[k];
    return {p, varlena_size(p)};
  }
  return {static_cast<const char *>(vec.values) + size_t(k) * t.len,
          static_cast<size_t>(t.len)};
}

/*
 * Check a chunk's arrays against the values it was built from.
 * 1. The flags: none if no row is null, else ty's null bit alone.
 * 2. The values, by the codes if there are any, each below dict_n.
 * 3. A null row's value can be read: zero bytes, or an empty varlena.
 * 4. The alignment: 8 of a fixed type's array, 4 of a long varlena.
 */
void check_vec(const ty_chunk_t *chunk, const ty_chunk_type_t &t,
               const std::vector<ty_chunk_value_t> &v) {
  ty_chunk_vec_t vec;
  ty_chunk_vec(chunk, vec);
  REQUIRE(vec.n == v.size());
  // 1. The flags.
  bool any = false;
  for (const ty_chunk_value_t &x : v) {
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
    } else if (!vec.codes &&
               d != (t.len < 0 ? make_varlena("") : std::string(t.len, '\0'))) {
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

/* Build a chunk, open it, and check every row reads back. */
ty_chunk_built_t round_trip(const ty_chunk_desc_t &col,
                            const std::vector<ty_chunk_value_t> &v) {
  ty_chunk_built_t b;
  REQUIRE(ty_chunk_build(col, v, b) == 0);
  ty_chunk_t *chunk = nullptr;
  REQUIRE(ty_chunk_open(b.file, col.type, chunk) == 0);
  check_vec(chunk, col.type, v);
  REQUIRE(ty_chunk_rows(chunk) == v.size());
  // The first row that does not read back: one assertion a chunk.
  uint32_t bad = ty_chunk_rows(chunk);
  for (uint32_t i = 0; i < v.size(); i++) {
    std::string_view d;
    int r = ty_chunk_get(chunk, i, d);
    if (v[i].isnull ? r != 1 : r != 0 || d != v[i].datum) {
      bad = std::min(bad, i);
    }
  }
  CHECK(bad == v.size());
  ty_chunk_close(chunk);
  return b;
}

/* An equality bound on key k. */
ty_chunk_bound_t eq(const std::string &k) {
  ty_chunk_bound_t b;
  b.has_lo = b.has_hi = true;
  b.lo = b.hi = k;
  return b;
}

/* A chunk's encoding, from its tail. */
int encoding_of(const std::string &file) {
  return static_cast<unsigned char>(file[file.size() - 38 + 8]);
}

/* A filter's kind, its first byte: 1 an exact set, 2 a bloom filter. */
int filter_kind(const std::string &filter) {
  return static_cast<unsigned char>(filter[0]);
}

/* An equality on key k. */
ty_chunk_bound_t equal_to(std::string k) {
  ty_chunk_bound_t b;
  b.not_null = b.has_in = true;
  b.in = {std::move(k)};
  return b;
}

/* Append v to out as 4 big-endian bytes. */
void put_be32(std::string &out, uint32_t v) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    out.push_back(static_cast<char>(v >> shift));
  }
}

/* The big-endian integer of 4 bytes at p. */
uint32_t get_be32(const char *p) {
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) {
    v = (v << 8) | static_cast<unsigned char>(p[i]);
  }
  return v;
}

/* The body of a chunk, and a file of another body, its CRC32C right. */
std::string body_of(const std::string &file) {
  const char *t = file.data() + file.size() - 38;
  std::string body(get_be32(t + 18), '\0');
  REQUIRE(ZSTD_decompress(body.data(), body.size(), file.data(),
                          get_be32(t + 14)) == body.size());
  return body;
}
std::string with_body(const std::string &file, const std::string &body) {
  const size_t zlen = get_be32(file.data() + file.size() - 38 + 14);
  std::string z(ZSTD_compressBound(body.size()), '\0');
  z.resize(ZSTD_compress(z.data(), z.size(), body.data(), body.size(), 3));
  std::string f = z + file.substr(zlen);
  const size_t t = f.size() - 38;
  std::string n;
  put_be32(n, static_cast<uint32_t>(z.size()));
  put_be32(n, static_cast<uint32_t>(body.size()));
  f.replace(t + 14, 8, n);
  n.clear();
  put_be32(n, ty_internal::crc32c(0, f.data(), f.size() - 8));
  f.replace(t + 30, 4, n);
  return f;
}

/* The message of opening file as a chunk of type t, or "" if it opens. */
std::string open_error(const std::string &file, const type_t &t) {
  ty_chunk_t *chunk = nullptr;
  if (0 == ty_chunk_open(file, t.chunk, chunk)) {
    ty_chunk_close(chunk);
    return "";
  }
  CHECK(nullptr == chunk);
  CHECK(ty_errnum() == TY_ERR_CORRUPT);
  return std::string(ty_errmsg());
}

/* The datum of type t for the number v: equal numbers give equal datums. */
std::string datum_of(const type_t &t, uint32_t v) {
  if (t.chunk.len < 0) {
    // Lengths on both sides of the short header's 126 bytes.
    return make_varlena(std::string(v % 140, char('a' + v % 26)) +
                        std::to_string(v));
  }
  // The number's bytes, repeated to the width.
  std::string d(t.chunk.len, '\0');
  for (size_t at = 0; at < d.size(); at += 8) {
    const uint64_t x = v;
    memcpy(&d[at], &x, std::min<size_t>(8, d.size() - at));
  }
  return d;
}

} // namespace

// Verify that each encoding reads back what was built.
// 1. Sorted int8 with no null: delta.
// 2. Repeated text: a dictionary.
// 3. Distinct text with nulls: plain.
// 4. A text of 2,048 bytes: in the chunk, as every value is.
TEST_CASE("a chunk reads back in each encoding") {
  // 1. Sorted integers.
  std::vector<std::string> ints;
  for (int i = 0; i < 1000; i++) {
    ints.push_back(datum(type_int8, std::to_string(1000 + i * 3)));
  }
  ty_chunk_built_t b = round_trip(column(type_int8), values(ints));
  CHECK(b.stats.sorted);
  CHECK(b.stats.distinct == 1000);
  // 2. Repeated text.
  std::vector<std::string> kinds;
  for (int i = 0; i < 1000; i++) {
    kinds.push_back(datum(type_text, i % 3 ? "click" : "view"));
  }
  b = round_trip(column(type_text), values(kinds));
  CHECK(b.stats.distinct == 2);
  // 3. Distinct text, every tenth null.
  std::vector<std::string> names;
  std::vector<uint8_t> null;
  for (int i = 0; i < 500; i++) {
    names.push_back(datum(type_text, "name" + std::to_string(i)));
    null.push_back(i % 10 == 0);
  }
  b = round_trip(column(type_text), values(names, null));
  CHECK(b.stats.nulls == 50);
  // 4. A value of 2,048 bytes.
  std::vector<std::string> docs = {datum(type_text, "short"),
                                   datum(type_text, std::string(2048, 'x'))};
  b = round_trip(column(type_text), values(docs));
  CHECK(b.stats.distinct == 2);
}

// Verify that a changed byte of a chunk is found by its CRC32C.
// 1. Build a chunk.
// 2. Change one byte of its body; opening fails with TY_ERR_CORRUPT.
TEST_CASE("a chunk with a changed byte is corrupt") {
  // 1. Build.
  std::vector<std::string> d = {datum(type_int4, "1"), datum(type_int4, "7")};
  ty_chunk_built_t b;
  REQUIRE(ty_chunk_build(column(type_int4), values(d), b) == 0);
  // 2. Change a byte.
  b.file[0] = static_cast<char>(b.file[0] ^ 0x40);
  ty_chunk_t *chunk = nullptr;
  CHECK(ty_chunk_open(b.file, type_int4.chunk, chunk) == -1);
  CHECK(ty_errnum() == TY_ERR_CORRUPT);
}

// Verify a chunk whose magic is not this build's is refused: one made
// by the other build, debug or release, or with no magic at all.
// 1. Build a chunk.
// 2. Put the other build's magic at both ends of its tail: opening
//    fails with TY_ERR_CORRUPT, and says which build made it.
// 3. Put a magic of neither build: TY_ERR_CORRUPT, "bad magic".
TEST_CASE("a chunk of the other build is refused") {
  // 1. Build.
  std::vector<std::string> d = {datum(type_int4, "1"), datum(type_int4, "7")};
  ty_chunk_built_t b;
  REQUIRE(ty_chunk_build(column(type_int4), values(d), b) == 0);
  const size_t tail = b.file.size() - 38; /* the tail's first magic */
  // 2. The other build's.
#ifdef NDEBUG
  const char *other = "TYCD", *made = "chunk: file made by a debug build";
#else
  const char *other = "TYC1", *made = "chunk: file made by a release build";
#endif
  b.file.replace(tail, 4, other);
  b.file.replace(b.file.size() - 4, 4, other);
  ty_chunk_t *chunk = nullptr;
  CHECK(ty_chunk_open(b.file, type_int4.chunk, chunk) == -1);
  CHECK(ty_errnum() == TY_ERR_CORRUPT);
  CHECK(std::string(ty_errmsg()) == made);
  // 3. Neither.
  b.file.replace(tail, 4, "XXXX");
  b.file.replace(b.file.size() - 4, 4, "XXXX");
  CHECK(ty_chunk_open(b.file, type_int4.chunk, chunk) == -1);
  CHECK(ty_errnum() == TY_ERR_CORRUPT);
  CHECK(std::string(ty_errmsg()) == "chunk: bad magic");
}

// Verify the zonemap: min and max, NaN and infinity, cut min and max.
// 1. float8 with NaN and both infinities: min and max are finite.
// 2. Long keys are cut at 32 bytes, with the cut flags.
// 3. The statistics round trip through their encoding.
TEST_CASE("a chunk's zonemap keeps NaN and infinity in flags") {
  // 1. Floats.
  std::vector<std::string> f = {
      datum(type_float8, "2.5"), datum(type_float8, "NaN"),
      datum(type_float8, "-Infinity"), datum(type_float8, "-1"),
      datum(type_float8, "Infinity")};
  ty_chunk_built_t b = round_trip(column(type_float8), values(f));
  CHECK(b.stats.has_nan);
  CHECK(b.stats.has_pos_inf);
  CHECK(b.stats.has_neg_inf);
  CHECK(b.stats.min == key(type_float8, "-1"));
  CHECK(b.stats.max == key(type_float8, "2.5"));
  // 2. Long keys.
  std::vector<std::string> t = {datum(type_text, std::string(100, 'a')),
                                datum(type_text, std::string(100, 'b'))};
  b = round_trip(column(type_text), values(t));
  CHECK(b.stats.min_cut);
  CHECK(b.stats.max_cut);
  CHECK(b.stats.min.size() == TY_CHUNK_MINMAX_MAX);
  // 3. The encoding.
  std::string bytes;
  REQUIRE(ty_chunk_stats_encode(b.stats, bytes) == 0);
  std::string_view in = bytes;
  ty_chunk_stats_t st;
  REQUIRE(ty_chunk_stats_decode(in, st) == 0);
  CHECK(in.empty());
  CHECK(st.min == b.stats.min);
  CHECK(st.max_cut == b.stats.max_cut);
  CHECK(st.rows == 2);
}

// Verify the zonemap counts the rows that are NaN or an infinity, and the
// counts round trip (dg issue 65).
// 1. float8 with 2 NaN, 1 infinity, 3 minus infinity and 2 finite rows: the
//    counts are 2, 1 and 3.
// 2. They round trip through the encoding of the statistics.
// 3. A chunk with none writes no counts: the bytes are 12 fewer, and a chunk
//    that has the flags with no counts, as a chunk of the old build, reads
//    with counts of 0.
TEST_CASE("a chunk's zonemap counts the NaN and infinity rows") {
  // 1. The counts.
  std::vector<std::string> f = {
      datum(type_float8, "NaN"),       datum(type_float8, "2.5"),
      datum(type_float8, "-Infinity"), datum(type_float8, "NaN"),
      datum(type_float8, "Infinity"),  datum(type_float8, "-Infinity"),
      datum(type_float8, "-1"),        datum(type_float8, "-Infinity")};
  ty_chunk_built_t b = round_trip(column(type_float8), values(f));
  CHECK(b.stats.nan_rows == 2);
  CHECK(b.stats.pos_inf_rows == 1);
  CHECK(b.stats.neg_inf_rows == 3);
  // 2. The encoding.
  std::string with;
  REQUIRE(ty_chunk_stats_encode(b.stats, with) == 0);
  std::string_view in = with;
  ty_chunk_stats_t st;
  REQUIRE(ty_chunk_stats_decode(in, st) == 0);
  CHECK(in.empty());
  CHECK(st.nan_rows == 2);
  CHECK(st.pos_inf_rows == 1);
  CHECK(st.neg_inf_rows == 3);
  // 3. None, and the old build's.
  std::vector<std::string> g = {datum(type_float8, "2.5"),
                                datum(type_float8, "-1")};
  ty_chunk_built_t none = round_trip(column(type_float8), values(g));
  CHECK(none.stats.nan_rows == 0);
  b.stats.nan_rows = b.stats.pos_inf_rows = b.stats.neg_inf_rows = 0;
  std::string old;
  REQUIRE(ty_chunk_stats_encode(b.stats, old) == 0);
  CHECK(old.size() + 12 == with.size());
  in = old;
  ty_chunk_stats_t before;
  REQUIRE(ty_chunk_stats_decode(in, before) == 0);
  CHECK(in.empty());
  CHECK(before.has_nan);
  CHECK(before.nan_rows == 0);
}

// Verify the pruning test on ranges, equality, IN and nulls.
// 1. A chunk of int4 10 to 20: ranges inside and outside it.
// 2. Equality: the exact set rules out a value in range.
// 3. IS NULL and IS NOT NULL.
// 4. A float chunk with +Infinity is not skipped for x > 1e300.
TEST_CASE("pruning skips only chunks that cannot match") {
  auto k = [](int v) { return key(type_int4, std::to_string(v)); };
  // 1. Values 10, 12, ..., 20.
  std::vector<std::string> d;
  for (int v = 10; v <= 20; v += 2) {
    d.push_back(datum(type_int4, std::to_string(v)));
  }
  ty_chunk_desc_t col = column(type_int4);
  ty_chunk_built_t b;
  REQUIRE(ty_chunk_build(col, values(d), b) == 0);
  ty_chunk_bound_t gt;
  gt.has_lo = true;
  gt.lo_incl = false;
  gt.lo = k(20);
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter, gt));
  gt.lo = k(19);
  CHECK(ty_chunk_may_match(col, b.stats, b.filter, gt));
  ty_chunk_bound_t lt;
  lt.has_hi = true;
  lt.hi_incl = false;
  lt.hi = k(10);
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter, lt));
  // 2. Equality: 13 is in range, but not in the set.
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter, eq(k(13))));
  CHECK(ty_chunk_may_match(col, b.stats, b.filter, eq(k(14))));
  ty_chunk_bound_t in;
  in.has_in = true;
  in.in = {k(3), k(13)};
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter, in));
  in.in.push_back(k(16));
  CHECK(ty_chunk_may_match(col, b.stats, b.filter, in));
  // 3. Nulls.
  ty_chunk_bound_t isnull;
  isnull.is_null = true;
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter, isnull));
  ty_chunk_built_t allnull;
  std::vector<std::string> nd = {"", ""};
  REQUIRE(ty_chunk_build(col, values(nd, {true, true}), allnull) == 0);
  CHECK(ty_chunk_may_match(col, allnull.stats, allnull.filter, isnull));
  ty_chunk_bound_t notnull;
  notnull.not_null = true;
  CHECK_FALSE(ty_chunk_may_match(col, allnull.stats, allnull.filter, notnull));
  // 4. Infinity above every finite value.
  ty_chunk_desc_t fcol = column(type_float8);
  std::vector<std::string> f = {datum(type_float8, "1"),
                                datum(type_float8, "Infinity")};
  ty_chunk_built_t fb;
  REQUIRE(ty_chunk_build(fcol, values(f), fb) == 0);
  ty_chunk_bound_t big;
  big.has_lo = true;
  big.lo_incl = false;
  big.lo = key(type_float8, "1e+300");
  CHECK(ty_chunk_may_match(fcol, fb.stats, fb.filter, big));
}

// Verify that a chunk takes a dictionary only where it is smaller than
// plain, and delta for sorted integers.
// 1. 1,000 rows of 4 distinct text values: a dictionary.
// 2. 1,000 distinct text values: plain.
// 3. 1,000 ascending int4 values with no null: delta.
// 4. Each reads back.
TEST_CASE("a chunk takes a dictionary only where it is smaller") {
  // 1. Few distinct values.
  std::vector<std::string> few, many, ints;
  for (int i = 0; i < 1000; i++) {
    few.push_back(datum(type_text, "value-" + std::to_string(i % 4)));
    many.push_back(datum(type_text, "value-" + std::to_string(i)));
    ints.push_back(datum(type_int4, std::to_string(i * 3)));
  }
  ty_chunk_built_t b = round_trip(column(type_text), values(few));
  CHECK(encoding_of(b.file) == 2);
  // 2. Many.
  b = round_trip(column(type_text), values(many));
  CHECK(encoding_of(b.file) == 1);
  // 3. Sorted integers.
  b = round_trip(column(type_int4), values(ints));
  CHECK(encoding_of(b.file) == 3);
}

// Verify that a fixed type's values take their bytes alone in a body, and
// that a chunk takes a dictionary just where it is smaller (ISSUE.md 2.10).
// 1. For int4 and a 16-byte type, 100 rows of k distinct values, unsorted,
//    for k from 2 to 100, and with nulls.
// 2. Plain would be the header, the flags, and the rows' bytes; a
//    dictionary the header, the flags, its size, its values' bytes, the
//    bits, and the codes.
// 3. The chunk takes the smaller, and its body is that size.
TEST_CASE("a fixed type's chunk holds its values' bytes alone") {
  const size_t hdr = 6, n = 100;
  std::set<int> encodings;
  for (const type_t *t : {&type_int4, &type_w16}) {
    for (bool nulls : {false, true}) {
      for (size_t k = 2; k <= n; k++) {
        CAPTURE(t->chunk.len);
        CAPTURE(nulls);
        CAPTURE(k);
        // 1. The values, in an order that is not sorted.
        std::vector<std::string> d;
        std::vector<uint8_t> null;
        std::set<uint32_t> kinds;
        for (size_t i = 0; i < n; i++) {
          d.push_back(datum_of(*t, uint32_t(n - 1 - i) % k));
          null.push_back(nulls && i % 9 == 4);
          if (!null.back())
            kinds.insert(uint32_t(n - 1 - i) % k);
        }
        ty_chunk_built_t b = round_trip(column(*t), values(d, null));
        // 2. The two sizes.
        const size_t len = t->chunk.len, flags = nulls ? n : 0;
        const size_t plain = hdr + flags + n * len;
        const size_t bits = std::bit_width(kinds.size() - 1);
        const size_t dict =
            hdr + flags + 4 + kinds.size() * len + 1 + (n * bits + 7) / 8;
        // 3. The smaller.
        const int enc = encoding_of(b.file);
        encodings.insert(enc);
        CHECK(enc == (dict < plain ? 2 : 1));
        CHECK(body_of(b.file).size() == std::min(dict, plain));
      }
    }
  }
  CHECK(encodings == std::set<int>{1, 2});
}

// Verify that every width reads back in every encoding, as arrays and row by
// row, with no null, some and all.
// 1. Each width, and a varlena, at sizes around a byte and a vector, and a
// large one.
// 2. Values of few kinds, so a dictionary where it is smaller; of many, so
//    plain; and rising, so delta of the integers.
// 3. No null, every seventh row, all but one, and all; a null row first.
TEST_CASE("a chunk of each width reads back as arrays") {
  std::set<int> encodings;
  for (const type_t *ct : {&type_w1, &type_int2, &type_int4, &type_int8,
                           &type_w4, &type_w16, &type_w64, &type_text}) {
    const ty_chunk_desc_t col = column(*ct);
    // 1. The sizes.
    for (uint32_t n : {0u, 1u, 2u, 7u, 8u, 9u, 17u, 1000u}) {
      for (int kind = 0; kind < 3; kind++) {
        // 2. The values.
        std::vector<std::string> d;
        for (uint32_t i = 0; i < n; i++) {
          d.push_back(datum_of(*ct, 0 == kind   ? i * 7 % 3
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
          CAPTURE(ct->name);
          CAPTURE(n);
          CAPTURE(kind);
          CAPTURE(nulls);
          ty_chunk_built_t b = round_trip(col, values(d, null));
          encodings.insert(encoding_of(b.file));
        }
      }
    }
  }
  CHECK(encodings == std::set<int>{1, 2, 3});
}

// Verify that the packed codes and deltas read back at each width.
// 1. Deltas of 0 to 63 bits, of int8, and the largest, of 64.
// 2. Dictionaries of 1 value to half of TY_CHUNK_ITEM_MAX: codes of 0 to 9
//    bits, or 13 in a release build.
TEST_CASE("a chunk's packed fields read back at each width") {
  // 1. Deltas: a small one, then the widest, then small ones.
  for (int bits = 0; bits <= 64; bits++) {
    std::vector<std::string> d;
    int64_t v = 64 == bits ? std::numeric_limits<int64_t>::min() : -5;
    const uint64_t big = 0 == bits ? 0 : uint64_t(1) << (bits - 1);
    for (int i = 0; i < 20; i++) {
      d.emplace_back(reinterpret_cast<const char *>(&v), 8);
      const uint64_t step = i == 3 ? big : bits > 1 ? uint64_t(i % 2) : 0;
      v = int64_t(uint64_t(v) + step);
    }
    CAPTURE(bits);
    ty_chunk_built_t b = round_trip(column(type_int8), values(d));
    CHECK(encoding_of(b.file) == 3);
  }
  // 2. Codes.
  for (uint32_t kinds :
       {1u, 2u, 3u, 4u, 5u, 16u, 17u, 256u, 257u, TY_CHUNK_ITEM_MAX / 2}) {
    std::vector<std::string> d;
    for (uint32_t i = 0; i < TY_CHUNK_ITEM_MAX; i++) {
      d.push_back(datum_of(type_w16, i * 7919 % kinds));
    }
    CAPTURE(kinds);
    ty_chunk_built_t b = round_trip(column(type_w16), values(d));
    CHECK(encoding_of(b.file) == 2);
  }
}

// Verify that a chunk has at most TY_CHUNK_ITEM_MAX rows, so a
// dictionary's codes fit 16 bits.
// 1. TY_CHUNK_ITEM_MAX values, each distinct, then each twice: a chunk.
// 2. One value more fails to build.
// 3. A chunk whose body and tail say TY_CHUNK_READ_MAX + 1 rows fails
//    to open; a build reads up to TY_CHUNK_READ_MAX, not its own limit.
TEST_CASE("a chunk has at most TY_CHUNK_ITEM_MAX rows") {
  // 1. As many values as a chunk holds.
  for (uint32_t kinds : {TY_CHUNK_ITEM_MAX, TY_CHUNK_ITEM_MAX / 2}) {
    std::vector<std::string> d;
    for (uint32_t i = 0; i < TY_CHUNK_ITEM_MAX; i++) {
      d.push_back(datum_of(type_w16, i % kinds));
    }
    CAPTURE(kinds);
    ty_chunk_built_t b = round_trip(column(type_w16), values(d));
  }
  // 2. One more.
  std::vector<std::string> d;
  for (uint32_t i = 0; i <= TY_CHUNK_ITEM_MAX; i++) {
    d.push_back(datum_of(type_w16, i % 2));
  }
  std::vector<ty_chunk_value_t> v = values(d);
  ty_chunk_built_t b;
  CHECK(-1 == ty_chunk_build(column(type_w16), v, b));
  CHECK(TY_ERR_INVALID == ty_errnum());
  // 3. A chunk of too many rows: its body's rows, its tail's and its CRC32C.
  d.pop_back();
  b = round_trip(column(type_w16), values(d));
  std::string rows;
  put_be32(rows, TY_CHUNK_READ_MAX + 1);
  std::string body = body_of(b.file);
  body.replace(1, 4, rows);
  std::string f = with_body(b.file, body);
  const size_t t = f.size() - 38;
  f.replace(t + 10, 4, rows);
  std::string crc;
  put_be32(crc, ty_internal::crc32c(0, f.data(), f.size() - 8));
  f.replace(t + 30, 4, crc);
  CHECK(std::string::npos != open_error(f, type_w16).find("too many rows"));
}

#ifndef NDEBUG
// Verify that a debug build reads a debug chunk of more than
// TY_CHUNK_ITEM_MAX rows, up to TY_CHUNK_READ_MAX: a debug writer of before
// had no row limit.
// 1. Build a delta chunk of TY_CHUNK_ITEM_MAX int4 values, each 17, and
//    give its body and its tail one row more, with its CRC32C right: the
//    deltas of 0 bits hold any count.
// 2. Open it with the debug reader.
// 3. Every row reads back as 17.
TEST_CASE("a debug chunk opens above TY_CHUNK_ITEM_MAX") {
  // 1. The chunk, of one row more.
  const uint32_t n = TY_CHUNK_ITEM_MAX + 1;
  REQUIRE(n <= TY_CHUNK_READ_MAX);
  std::vector<std::string> d(TY_CHUNK_ITEM_MAX, datum(type_int4, "17"));
  ty_chunk_built_t b = round_trip(column(type_int4), values(d));
  REQUIRE(encoding_of(b.file) == 3);
  std::string rows;
  put_be32(rows, n);
  std::string body = body_of(b.file);
  body.replace(1, 4, rows);
  std::string f = with_body(b.file, body);
  const size_t t = f.size() - 38;
  f.replace(t + 10, 4, rows);
  std::string crc;
  put_be32(crc, ty_internal::crc32c(0, f.data(), f.size() - 8));
  f.replace(t + 30, 4, crc);
  // 2. Open it.
  ty_chunk_t *chunk = nullptr;
  REQUIRE(0 == ty_chunk_open(f, type_int4.chunk, chunk));
  // 3. Read the rows.
  REQUIRE(ty_chunk_rows(chunk) == n);
  uint32_t bad = n;
  for (uint32_t i = 0; i < n; i++) {
    std::string_view v;
    int32_t x = 0;
    if (0 != ty_chunk_get(chunk, i, v) || v.size() != 4 ||
        (memcpy(&x, v.data(), 4), 17 != x)) {
      bad = std::min(bad, i);
    }
  }
  CHECK(bad == n);
  ty_chunk_close(chunk);
}
#endif

// Verify that a varlena with a 4-byte header is aligned, wherever the body
// has it.
// 1. Long varlenas after short ones of 0 to 7 bytes, in plain encoding.
// 2. The same as a dictionary's values.
TEST_CASE("a chunk's long varlenas are aligned to 4") {
  for (int first = 0; first < 8; first++) {
    std::vector<std::string> d;
    // 1. Plain. check_vec sees the alignment.
    for (int i = 0; i < 40; i++) {
      d.push_back(make_varlena(std::string(first + i % 3, 'a' + i % 26)));
      d.push_back(make_varlena(std::string(127 + i, 'A' + i % 26)));
    }
    ty_chunk_built_t b = round_trip(column(type_text), values(d));
    // 2. A dictionary.
    std::vector<std::string> many;
    for (int i = 0; i < 10; i++) {
      many.insert(many.end(), d.begin(), d.end());
    }
    b = round_trip(column(type_text), values(many));
    CHECK(encoding_of(b.file) == 2);
  }
}

// Verify a chunk of few, tiny varlenas reads back: its body is short, so a
// std::string that held it inline would move the bytes the chunk's pointers
// name (ISSUE.md 1.13). A library whose strings keep 22 bytes inline has the
// bytes in the chunk then, and the pointers must be into the chunk's own.
// 1. Plain text chunks of 0 to 4 rows of 0 to 2 bytes each.
// 2. The same, in a dictionary.
TEST_CASE("a chunk of a few tiny varlenas reads back") {
  for (int rows = 0; rows <= 4; rows++) {
    for (int len = 0; len <= 2; len++) {
      std::vector<std::string> d;
      for (int i = 0; i < rows; i++)
        d.push_back(make_varlena(std::string(len, 'a' + i)));
      ty_chunk_built_t b = round_trip(column(type_text), values(d));
      // 2. A dictionary: one value, many rows.
      std::vector<std::string> same(40, make_varlena(std::string(len, 'z')));
      round_trip(column(type_text), values(same));
    }
  }
}

// Verify that the build refuses a value that is no whole varlena: it built
// a chunk that did not open, when the row was gone from the row store.
// 1. A header longer than the value, one shorter, and an empty value.
// 2. Each one alone among good values is TY_ERR_INVALID.
TEST_CASE("a chunk is not built of a badly made varlena") {
  const std::string good = make_varlena("abc");
  std::string longer = good, shorter = good + "x";
  longer.pop_back();
  for (const std::string &bad : {longer, shorter, std::string()}) {
    CAPTURE(bad.size());
    std::vector<std::string> d = {good, bad, good};
    ty_chunk_built_t b;
    CHECK(-1 == ty_chunk_build(column(type_text), values(d), b));
    CHECK(TY_ERR_INVALID == ty_errnum());
  }
}

// Verify that a badly made chunk, whose CRC32C is right, fails to open.
// 1. Plain int4: a value cut short; a flag byte that is none; a null row
//    that is not zeros; another type's width.
// 2. Plain text: a header that is not the length; a compressed varlena; a
//    TOAST pointer; an empty value.
// 3. Delta: of a type with no delta; of another width; a width of 65 bits.
// 4. A dictionary: more values than rows; a code past it; 17-bit codes.
// 5. An unknown encoding, and a row count that is not the tail's.
TEST_CASE("a badly made chunk fails to open") {
  const size_t hdr = 6; // the encoding, the rows, and the flags' byte
  auto changed = [](const std::string &file,
                    const std::function<void(std::string &)> &change) {
    std::string body = body_of(file);
    change(body);
    return with_body(file, body);
  };
  // 1. Plain int4, unsorted, so not delta.
  ty_chunk_built_t b = round_trip(
      column(type_int4),
      values({datum(type_int4, "7"), datum(type_int4, "3")}, {false, true}));
  REQUIRE(encoding_of(b.file) == 1);
  // The flags at hdr, then each row's 4 bytes: the null's are zeros.
  REQUIRE(body_of(b.file).size() == hdr + 2 + 2 * 4);
  CHECK("" == open_error(changed(b.file, [](std::string &) {}), type_int4));
  CHECK("" != open_error(changed(b.file, [](std::string &s) { s.pop_back(); }),
                         type_int4));
  CHECK("" != open_error(changed(b.file, [&](std::string &s) { s[hdr] = 1; }),
                         type_int4));
  CHECK("" !=
        open_error(changed(b.file, [&](std::string &s) { s[hdr + 1] = 3; }),
                   type_int4));
  CHECK("" != open_error(changed(b.file, [&](std::string &s) { s[hdr] = 2; }),
                         type_int4));
  CHECK("" !=
        open_error(changed(b.file, [&](std::string &s) { s[hdr + 2 + 7] = 1; }),
                   type_int4));
  CHECK("" != open_error(b.file, type_int8));
  CHECK("" != open_error(b.file, type_text));

  // 2. Plain text: the length is at hdr, the varlena's header after it.
  b = round_trip(column(type_text),
                 values({datum(type_text, "abc"), datum(type_text, "de")}));
  REQUIRE(encoding_of(b.file) == 1);
  for (int first : {(5 << 1) | 1, (3 << 1) | 1, 0x01, 0x12, 0x10}) {
    CAPTURE(first);
    CHECK("" !=
          open_error(changed(b.file,
                             [&](std::string &s) { s[hdr + 4] = char(first); }),
                     type_text));
  }
  CHECK("" != open_error(changed(b.file,
                                 [&](std::string &s) {
                                   s.replace(hdr, 8, std::string(4, '\0'));
                                 }),
                         type_text));

  // A null's length is 0: the last row's, here given 1 and a byte.
  b = round_trip(
      column(type_text),
      values({datum(type_text, "a"), datum(type_text, "b")}, {false, true}));
  REQUIRE(encoding_of(b.file) == 1);
  CHECK("" != open_error(changed(b.file,
                                 [](std::string &s) {
                                   s.back() = 1;
                                   s.push_back('x');
                                 }),
                         type_text));
  // A 4-byte header of the right length, but compressed.
  b = round_trip(column(type_text),
                 values({datum(type_text, std::string(200, 'a'))}));
  CHECK("" !=
        open_error(changed(b.file, [&](std::string &s) { s[hdr + 4] |= 2; }),
                   type_text));

  // 3. Delta: the base is at hdr, the width at hdr + 8, the bits after.
  b = round_trip(column(type_int4),
                 values({datum(type_int4, "1"), datum(type_int4, "2"),
                         datum(type_int4, "3")}));
  REQUIRE(encoding_of(b.file) == 3);
  CHECK("" != open_error(b.file, type_w4));
  CHECK("" != open_error(b.file, type_int8));
  CHECK("" !=
        open_error(changed(b.file, [&](std::string &s) { s[hdr + 8] = 8; }),
                   type_int4));
  CHECK("" != open_error(changed(b.file,
                                 [&](std::string &s) {
                                   s[hdr + 9] = 65;
                                   s.append(100, 'x');
                                 }),
                         type_int4));

  // 4. A dictionary of 2 decimals: its size is at hdr, its values take 16
  //    bytes each, then the bits, and the codes.
  std::vector<std::string> d;
  for (uint32_t i = 0; i < 40; i++) {
    d.push_back(datum_of(type_w16, i % 2));
  }
  b = round_trip(column(type_w16), values(d));
  REQUIRE(encoding_of(b.file) == 2);
  CHECK(std::string::npos !=
        open_error(changed(b.file, [&](std::string &s) { s[hdr + 3] = 41; }),
                   type_w16)
            .find("dictionary larger"));
  CHECK("" != open_error(changed(b.file,
                                 [&](std::string &s) {
                                   // 2-bit codes of 0xff: 3, past it.
                                   s[hdr + 4 + 32] = 2;
                                   s.append(10, '\xff');
                                 }),
                         type_w16));
  CHECK("" != open_error(changed(b.file,
                                 [&](std::string &s) {
                                   s[hdr + 4 + 32] = 17;
                                   s.append(400, '\0');
                                 }),
                         type_w16));

  // 5. The encoding, and the rows.
  CHECK("" != open_error(changed(b.file, [](std::string &s) { s[0] = 4; }),
                         type_w16));
  CHECK(std::string::npos !=
        open_error(changed(b.file, [](std::string &s) { s[4] ^= 1; }), type_w16)
            .find("row counts"));
}

// Verify that the sizes in a chunk's bytes are checked before they are used,
// with a CRC32C that is right.
// 1. A tail that says the body has more bytes than its zstd frame, or fewer:
//    the open fails for that, before it takes the memory.
// 2. A bloom filter that says it has a number of bits near 2^32, whose bytes
//    are too few: the chunk may match, and no byte past the filter is read.
TEST_CASE("a chunk's sizes that its bytes do not have are refused") {
  // 1. The body's size, in the tail.
  ty_chunk_built_t b =
      round_trip(column(type_int4), values({datum(type_int4, "7")}));
  const uint32_t raw = static_cast<uint32_t>(body_of(b.file).size());
  for (uint32_t size : {0u, raw - 1, raw + 1, 0xffffffffu}) {
    CAPTURE(size);
    std::string f = b.file, n;
    const size_t t = f.size() - 38;
    put_be32(n, size);
    f.replace(t + 18, 4, n);
    n.clear();
    put_be32(n, ty_internal::crc32c(0, f.data(), f.size() - 8));
    f.replace(t + 30, 4, n);
    CHECK(std::string::npos != open_error(f, type_int4).find("body size"));
  }

  // 2. The filter's: its kind, 7 probes, and the bits.
  for (uint32_t nbits : {33u, 0xfffffff8u, 0xfffffff9u, 0xffffffffu}) {
    CAPTURE(nbits);
    std::string filter = "\x02\x07";
    put_be32(filter, nbits);
    filter.append(4, '\0');
    CHECK(ty_chunk_may_match(column(type_int4), b.stats, filter,
                             equal_to(key(type_int4, "7"))));
  }
}

// Verify that a body cut short anywhere fails to open, with its CRC32C
// right: no read goes past it.
// 1. A chunk of each encoding, of a fixed type and of a varlena, with nulls
//    and without.
// 2. Each prefix of its body fails; the whole opens.
TEST_CASE("a chunk's body cut short fails to open") {
  struct one_t {
    const type_t *type;
    bool nulls;
    uint32_t kinds;
  };
  // 1. The chunks: delta, plain, and a dictionary.
  for (const one_t &o :
       {one_t{&type_int8, false, 0}, one_t{&type_int4, false, 97},
        one_t{&type_int4, true, 97}, one_t{&type_text, false, 97},
        one_t{&type_text, true, 97}, one_t{&type_text, false, 3},
        one_t{&type_text, true, 3}, one_t{&type_w16, true, 3}}) {
    std::vector<std::string> d;
    std::vector<uint8_t> null;
    for (uint32_t i = 0; i < 90; i++) {
      d.push_back(datum_of(*o.type, o.kinds ? i * 41 % o.kinds : i * 5));
      null.push_back(o.nulls && i % 9 == 4);
    }
    const ty_chunk_desc_t col = column(*o.type);
    ty_chunk_built_t b = round_trip(col, values(d, null));
    const std::string body = body_of(b.file);
    // 2. Each prefix.
    for (size_t len = 0; len < body.size(); len++) {
      CAPTURE(len);
      CHECK("" != open_error(with_body(b.file, body.substr(0, len)), *o.type));
    }
    CHECK("" == open_error(with_body(b.file, body), *o.type));
  }
}

// Verify that the filter is an exact set while its keys total 4 KB or
// less, and a bloom filter above, with no false negative and few false
// positives.
// 1. As many int8 values as 4 KB of keys holds: an exact set, which
//    answers each value and no other.
// 2. One more value: a bloom filter, which answers each value.
// 3. Of 1,000 values outside the chunk's set, between its min and max,
//    under 5 may match.
// 4. Of 200 lists of 100 such values each, under 10% may match.
TEST_CASE("the filter is an exact set to 4 KB of keys, a bloom filter above") {
  const size_t ksize = key(type_int8, "1").size();
  const size_t fit = 4096 / ksize;
  auto build = [&](size_t n) {
    std::vector<std::string> d;
    for (size_t i = 0; i < n; i++) {
      d.push_back(datum(type_int8, std::to_string(i * 2)));
    }
    ty_chunk_built_t b;
    REQUIRE(ty_chunk_build(column(type_int8), values(d), b) == 0);
    return b;
  };
  auto eq = [&](size_t v) {
    return equal_to(key(type_int8, std::to_string(v)));
  };
  // 1. The exact set.
  ty_chunk_built_t b = build(fit);
  REQUIRE(filter_kind(b.filter) == 1);
  for (size_t i = 0; i < fit; i++) {
    REQUIRE(
        ty_chunk_may_match(column(type_int8), b.stats, b.filter, eq(i * 2)));
    REQUIRE_FALSE(ty_chunk_may_match(column(type_int8), b.stats, b.filter,
                                     eq(i * 2 + 1)));
  }
  // 2. The bloom filter.
  const size_t n = fit + 1;
  b = build(n);
  REQUIRE(filter_kind(b.filter) == 2);
  CHECK(b.filter.size() == 6 + (n * 20 + 7) / 8);
  for (size_t i = 0; i < n; i++) {
    REQUIRE(
        ty_chunk_may_match(column(type_int8), b.stats, b.filter, eq(i * 2)));
  }
  // 3. Few false positives.
  int fp = 0;
  for (size_t i = 0; i < 1000; i++) {
    fp += ty_chunk_may_match(column(type_int8), b.stats, b.filter,
                             eq((i % n) * 2 + 1));
  }
  CHECK(fp < 5);
  // 4. Lists.
  std::mt19937_64 rng(250);
  int lists = 0;
  for (int i = 0; i < 200; i++) {
    ty_chunk_bound_t in;
    in.has_in = true;
    for (int j = 0; j < 100; j++) {
      in.in.push_back(key(type_int8, std::to_string(rng() % (n - 1) * 2 + 1)));
    }
    lists += ty_chunk_may_match(column(type_int8), b.stats, b.filter, in);
  }
  CHECK(lists < 20);
}

// Verify that a chunk's bytes hold no filter, and that those of an older
// build, which do, are read as before.
// 1. Chunks with an exact set and with a bloom filter: the tail says the
//    filter has no bytes, and the sizes of the parts add up.
// 2. Put the filter where an older build did, with its size in the tail and
//    the CRC32C right: the chunk opens, and each row reads back.
// 3. One byte of that filter changed: the CRC32C refuses it, as before.
TEST_CASE("a chunk holds no filter, and one that does is read") {
  for (const size_t n : {size_t{10}, size_t{900}}) {
    CAPTURE(n);
    // 1. The chunk.
    std::vector<std::string> d;
    for (size_t i = 0; i < n; i++) {
      d.push_back(datum(type_int8, std::to_string(i * 7919 % 100003)));
    }
    const ty_chunk_built_t b = round_trip(column(type_int8), values(d));
    REQUIRE(filter_kind(b.filter) == (10 == n ? 1 : 2));
    const size_t t = b.file.size() - 38;
    CHECK(0 == get_be32(b.file.data() + t + 26));
    CHECK(t == get_be32(b.file.data() + t + 14) +
                   size_t{get_be32(b.file.data() + t + 22)});
    // 2. The older layout.
    std::string old = b.file, word;
    put_be32(word, static_cast<uint32_t>(b.filter.size()));
    old.replace(t + 26, 4, word);
    old.insert(t, b.filter);
    word.clear();
    put_be32(word, ty_internal::crc32c(0, old.data(), old.size() - 8));
    old.replace(old.size() - 8, 4, word);
    ty_chunk_t *chunk = nullptr;
    REQUIRE(0 == ty_chunk_open(old, type_int8.chunk, chunk));
    REQUIRE(n == ty_chunk_rows(chunk));
    size_t same = 0;
    for (size_t i = 0; i < n; i++) {
      std::string_view v;
      same += 0 == ty_chunk_get(chunk, uint32_t(i), v) && v == d[i];
    }
    CHECK(n == same);
    ty_chunk_close(chunk);
    // 3. A changed byte.
    old[t + 3] ^= 1;
    CHECK(std::string::npos != open_error(old, type_int8).find("CRC32C"));
  }
}

// Verify that pruning never skips a chunk holding a match.
// 1. Build random int4 chunks, some with nulls.
// 2. For random ranges, equalities and IN lists, compare the
//    pruning test with a test of every value: a skip must mean no
//    value matches.
TEST_CASE("pruning never skips a match") {
  std::mt19937 rng(7);
  ty_chunk_desc_t col = column(type_int4);
  auto k = [](int v) { return key(type_int4, std::to_string(v)); };
  for (int round = 0; round < 200; round++) {
    // 1. A random chunk.
    int n = 1 + static_cast<int>(rng() % 50);
    int spread = 1 + static_cast<int>(rng() % 1000);
    std::vector<int> v(n);
    std::vector<std::string> d(n);
    std::vector<uint8_t> null(n);
    for (int i = 0; i < n; i++) {
      v[i] = static_cast<int>(rng() % spread) - spread / 2;
      d[i] = datum(type_int4, std::to_string(v[i]));
      null[i] = rng() % 7 == 0;
    }
    ty_chunk_built_t b;
    REQUIRE(ty_chunk_build(col, values(d, null), b) == 0);
    // 2. Random bounds against every value.
    for (int q = 0; q < 20; q++) {
      int lo = static_cast<int>(rng() % spread) - spread / 2;
      int hi = lo + static_cast<int>(rng() % 50);
      ty_chunk_bound_t bd;
      bool match = false;
      if (q % 3 == 0) {
        bd = eq(k(lo));
        for (int i = 0; i < n; i++) {
          match = match || (!null[i] && v[i] == lo);
        }
      } else if (q % 3 == 1) {
        bd.has_lo = bd.has_hi = true;
        bd.lo = k(lo);
        bd.hi = k(hi);
        for (int i = 0; i < n; i++) {
          match = match || (!null[i] && v[i] >= lo && v[i] <= hi);
        }
      } else {
        bd.has_in = true;
        bd.in = {k(lo), k(hi)};
        for (int i = 0; i < n; i++) {
          match = match || (!null[i] && (v[i] == lo || v[i] == hi));
        }
      }
      if (match) {
        CHECK(ty_chunk_may_match(col, b.stats, b.filter, bd));
      }
    }
  }
}

// Verify that an exact set answers a list of values exactly, whatever the
// list's length and order.
// 1. Build random chunks of short texts, whose keys have many lengths and
//    are often the start of one another.
// 2. Make random lists of 0 to 60 values, in no order and with repeats, most
//    of them in no row.
// 3. Confirm the chunk may match if, and only if, a row has one of them.
TEST_CASE("an exact set answers a list exactly") {
  std::mt19937 rng(11);
  const ty_chunk_desc_t col = column(type_text);
  const auto word = [&] {
    std::string w;
    for (size_t n = rng() % 5; n > 0; n--) {
      w.push_back("ab\xC3"[rng() % 3]);
    }
    return w;
  };
  int yes = 0, no = 0;
  for (int round = 0; round < 200; round++) {
    // 1. A random chunk.
    std::vector<std::string> d;
    std::set<std::string> keys;
    for (size_t n = 1 + rng() % 40; n > 0; n--) {
      const std::string w = word();
      d.push_back(datum(type_text, w));
      keys.insert(key(type_text, w));
    }
    ty_chunk_built_t b;
    REQUIRE(ty_chunk_build(col, values(d), b) == 0);
    REQUIRE(filter_kind(b.filter) == 1);
    for (size_t len : {0, 1, 2, 3, 8, 60}) {
      // 2. A random list: a value of a row one time in 50.
      ty_chunk_bound_t in;
      in.has_in = true;
      bool match = false;
      while (in.in.size() < len) {
        const std::string k = key(type_text, word());
        if (keys.contains(k) && 0 != rng() % 50) {
          continue;
        }
        match = match || keys.contains(k);
        in.in.push_back(k);
      }
      // 3. The answer.
      CHECK(match == ty_chunk_may_match(col, b.stats, b.filter, in));
      ++(match ? yes : no);
    }
  }
  CHECK(yes > 100);
  CHECK(no > 100);
}

// Verify that a filter cut short, or with a bad count, skips no match.
// 1. A chunk of 20 int4 values, an exact set.
// 2. Cut the filter at each length: an equality, and a list, of the last
//    value may match.
// 3. Give it a count of 2^32 - 1, and one of one key too many: the same.
TEST_CASE("a filter that is cut short skips no match") {
  // 1. The chunk.
  std::vector<std::string> d;
  for (int i = 0; i < 20; i++) {
    d.push_back(datum(type_int4, std::to_string(i)));
  }
  const ty_chunk_desc_t col = column(type_int4);
  ty_chunk_built_t b;
  REQUIRE(ty_chunk_build(col, values(d), b) == 0);
  REQUIRE(filter_kind(b.filter) == 1);
  ty_chunk_bound_t list;
  list.has_in = true;
  list.in = {key(type_int4, "19"), key(type_int4, "19")};
  const ty_chunk_bound_t one = equal_to(key(type_int4, "19"));
  // 2. Each length.
  for (size_t n = 0; n <= b.filter.size(); n++) {
    // A copy of its own size, so that a read past it is seen by asan.
    const std::vector<char> cut(b.filter.begin(), b.filter.begin() + n);
    const std::string_view f(cut.data(), n);
    CHECK(ty_chunk_may_match(col, b.stats, f, one));
    CHECK(ty_chunk_may_match(col, b.stats, f, list));
  }
  // 3. Bad counts, for a value of no row.
  ty_chunk_stats_t st = b.stats;
  st.max = key(type_int4, "99");
  list.in = {key(type_int4, "50"), key(type_int4, "51")};
  CHECK_FALSE(ty_chunk_may_match(col, st, b.filter, list));
  for (const char *count : {"\xFF\xFF\xFF\xFF", "\0\0\0\x15"}) {
    std::string f = b.filter;
    f.replace(1, 4, count, 4);
    CHECK(ty_chunk_may_match(col, st, f, equal_to(key(type_int4, "50"))));
    CHECK(ty_chunk_may_match(col, st, f, list));
  }
}

// Verify a chunk of short texts and external pointers: plain, a bloom
// filter of the whole keys' hashes, sorted false, and a cut max that
// prunes right.
// 1. Rows: "apple"; L1, "m" then 3,000 bytes, external; a null;
//    "zebra"; L2, "zz" then 3,000 bytes, external.
// 2. The chunk reads back, each pointer as it was given.
// 3. Plain encoding, a bloom filter, sorted false, 4 distinct; min is
//    "apple", whole; max is L2's key, cut.
// 4. = L1 and = L2 by their whole keys may match; = "absent" does not.
// 5. A lower bound at L2's whole key may match; one past its cut key
//    does not.
TEST_CASE("a chunk with external pointers prunes by their keys") {
  std::string l1 = "m", l2 = "zz";
  l1.resize(3000, 'q');
  l2.resize(3000, 'a');
  const std::string p1 = pointer(TY_CHUNK_EXT_TAG, TY_CHUNK_EXT_LEN, 1);
  const std::string p2 = pointer(TY_CHUNK_EXT_TAG, TY_CHUNK_EXT_LEN, 2);
  // 1. The rows.
  std::string k1 = key(type_text, l1), k2 = key(type_text, l2);
  const uint64_t h1 = ty_chunk_key_hash(k1), h2 = ty_chunk_key_hash(k2);
  k1.resize(TY_CHUNK_MINMAX_MAX);
  k2.resize(TY_CHUNK_MINMAX_MAX);
  std::string apple = datum(type_text, "apple");
  std::string zebra = datum(type_text, "zebra");
  std::vector<ty_chunk_value_t> v = {{apple, false, {}, 0},
                                     {p1, false, k1, h1},
                                     {"", true, {}, 0},
                                     {zebra, false, {}, 0},
                                     {p2, false, k2, h2}};
  // 2. Back.
  const ty_chunk_desc_t col = column(type_text);
  ty_chunk_built_t b = round_trip(col, v);
  // 3. Its form and statistics.
  CHECK(encoding_of(b.file) == 1);
  CHECK(filter_kind(b.filter) == 2);
  CHECK_FALSE(b.stats.sorted);
  CHECK(b.stats.distinct == 4);
  CHECK(b.stats.nulls == 1);
  CHECK(b.stats.min == key(type_text, "apple"));
  CHECK_FALSE(b.stats.min_cut);
  CHECK(b.stats.max == k2);
  CHECK(b.stats.max_cut);
  // 4. Equality.
  CHECK(
      ty_chunk_may_match(col, b.stats, b.filter, equal_to(key(type_text, l1))));
  CHECK(
      ty_chunk_may_match(col, b.stats, b.filter, equal_to(key(type_text, l2))));
  CHECK(ty_chunk_may_match(col, b.stats, b.filter,
                           equal_to(key(type_text, "apple"))));
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter,
                                 equal_to(key(type_text, "absent"))));
  // 5. Ranges past the cut max.
  ty_chunk_bound_t lo;
  lo.not_null = lo.has_lo = true;
  lo.lo = key(type_text, l2);
  CHECK(ty_chunk_may_match(col, b.stats, b.filter, lo));
  lo.lo = key(type_text, std::string(40, 'z'));
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter, lo));
}

// Verify a chunk refuses a pointer that is not an external pointer with
// its key, and a chunk with a malformed one fails to open.
// 1. A pointer of another tag: TY_ERR_INVALID.
// 2. An external pointer with no key: TY_ERR_INVALID.
// 3. A chunk of an external pointer and "abc" opens; with the pointer's
//    tag changed, or its mark to a short varlena's, it fails to open.
TEST_CASE("a chunk refuses a pointer that is not an external pointer") {
  const size_t hdr = 6; // the encoding, the rows, and the flags' byte
  const ty_chunk_desc_t col = column(type_text);
  ty_chunk_built_t b;
  // 1. Another tag.
  const std::string t = pointer(0x40, 22, 1);
  CHECK(ty_chunk_build(col, values({t}), b) == -1);
  CHECK(ty_errnum() == TY_ERR_INVALID);
  // 2. No key.
  const std::string p = pointer(TY_CHUNK_EXT_TAG, TY_CHUNK_EXT_LEN, 1);
  CHECK(ty_chunk_build(col, values({p}), b) == -1);
  CHECK(ty_errnum() == TY_ERR_INVALID);
  // 3. A malformed pointer in the chunk.
  const std::string k = key(type_text, "x").substr(0, TY_CHUNK_MINMAX_MAX);
  const std::string abc = datum(type_text, "abc");
  std::vector<ty_chunk_value_t> v = {{p, false, k, 1}, {abc, false, {}, 0}};
  b = round_trip(col, v);
  auto changed = [&](size_t at, char c) {
    std::string body = body_of(b.file);
    body[at] = c;
    return with_body(b.file, body);
  };
  CHECK("" ==
        open_error(changed(hdr + 4 + 1, char(TY_CHUNK_EXT_TAG)), type_text));
  CHECK("" != open_error(changed(hdr + 4 + 1, char(0x40)), type_text));
  CHECK("" != open_error(changed(hdr + 4, char((30 << 1) | 1)), type_text));
}

// Verify that keys of another version of their order prune nothing but
// by nulls.
// 1. Build an int4 chunk of 1 and 2 under version "1".
// 2. Under version "1", = 9 and > 9 skip it.
// 3. Under version "2", neither does; IS NULL still does.
TEST_CASE("a chunk of another version of its keys is not pruned by value") {
  // 1. The chunk.
  ty_chunk_desc_t col = column(type_int4);
  col.key_version = "1";
  ty_chunk_built_t b;
  REQUIRE(ty_chunk_build(col,
                         values({datum(type_int4, "1"), datum(type_int4, "2")}),
                         b) == 0);
  ty_chunk_bound_t eq9 = equal_to(key(type_int4, "9")), above, null;
  above.not_null = above.has_lo = true;
  above.lo = key(type_int4, "9");
  null.is_null = true;
  // 2. The same version.
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter, eq9));
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter, above));
  // 3. Another.
  col.key_version = "2";
  CHECK(ty_chunk_may_match(col, b.stats, b.filter, eq9));
  CHECK(ty_chunk_may_match(col, b.stats, b.filter, above));
  CHECK_FALSE(ty_chunk_may_match(col, b.stats, b.filter, null));
}

// Verify that a build whose key function fails, fails.
// 1. A key function that returns -1.
// 2. ty_chunk_build returns -1.
TEST_CASE("a build fails when a key cannot be made") {
  // 1. The function.
  ty_chunk_desc_t col = column(type_int4);
  col.key = [](const void *, std::string_view, std::string &) { return -1; };
  // 2. The build.
  ty_chunk_built_t b;
  CHECK(ty_chunk_build(col, values({datum(type_int4, "1")}), b) == -1);
}

// Verify that CRC32C is the Castagnoli one, by the table and by the CPU.
// 1. The check value of "123456789".
// 2. The CPU's way, if it has one, gives the table's at each length, and
//    a checksum continues over two calls.
TEST_CASE("CRC32C is the Castagnoli polynomial's") {
  // 1. The check value.
  CHECK(0xE3069283u == ty_internal::crc32c(0, "123456789", 9));
  // 2. Each length.
  std::string s;
  for (int i = 0; i < 100; i++) {
    s.push_back(static_cast<char>(i * 37));
  }
  const ty_internal::crc32c_fn cpu = ty_internal::crc32c_by_cpu();
  for (size_t n = 0; n <= s.size(); n++) {
    const uint32_t want = ty_internal::crc32c_by_table(0, s.data(), n);
    REQUIRE(want == ty_internal::crc32c(0, s.data(), n));
    if (cpu) {
      REQUIRE(want == cpu(0, s.data(), n));
    }
    const uint32_t half = ty_internal::crc32c(0, s.data(), n / 2);
    REQUIRE(want == ty_internal::crc32c(half, s.data() + n / 2, n - n / 2));
  }
}

// Verify a chunk's sketch counts its distinct keys, by the hash the header
// names, whatever filter the chunk has, an external value as one in place.
// 1. Build chunks of int4: nulls alone, 5 values in 900 rows (an exact
//    filter), and 1,000 values (a bloom filter). Each sketch has the
//    registers of its distinct keys' hashes, and nulls add none.
// 2. Build a chunk of text with 3 values in place, and one with the same
//    3 values, two of them external, each twice: the sketches are equal.
TEST_CASE("a chunk's sketch counts its distinct keys") {
  // The packed sketch of keys.
  auto sketch_of = [](const std::vector<std::string> &keys) {
    ty_hll_t h;
    REQUIRE(ty_hll_init(&h, TY_CHUNK_SKETCH_WIDTH) == 0);
    for (const std::string &k : keys) {
      ty_hll_add(&h, static_cast<uint32_t>(ty_chunk_key_hash(k) >> 32));
    }
    std::string p(TY_HLL_PACK_MAX(TY_CHUNK_SKETCH_WIDTH), '\0');
    p.resize(ty_hll_pack(&h, reinterpret_cast<uint8_t *>(p.data())));
    ty_hll_free(&h);
    return p;
  };
  // 1. Each filter.
  for (int distinct : {0, 5, 1000}) {
    INFO(distinct);
    const int rows = 5 == distinct ? 900 : 1000;
    std::vector<std::string> d, keys;
    std::vector<uint8_t> null;
    for (int i = 0; i < rows; i++) {
      const std::string t = std::to_string(distinct ? i % distinct : 0);
      d.push_back(datum(type_int4, t));
      null.push_back(0 == distinct);
      if (i < distinct) {
        keys.push_back(key(type_int4, t));
      }
    }
    ty_chunk_built_t b;
    REQUIRE(ty_chunk_build(column(type_int4), values(d, null), b) == 0);
    CHECK(filter_kind(b.filter) == (0 == distinct ? 0 : 5 == distinct ? 1 : 2));
    CHECK(b.sketch == sketch_of(keys));
  }
  // 2. External values.
  const std::vector<std::string> texts = {"a", std::string(3000, 'b'),
                                          std::string(3000, 'c')};
  std::vector<std::string> d, keys;
  for (const std::string &t : texts) {
    d.push_back(datum(type_text, t));
    keys.push_back(key(type_text, t));
  }
  ty_chunk_built_t whole, ext;
  REQUIRE(ty_chunk_build(column(type_text), values(d), whole) == 0);
  std::vector<std::string> ptr, cut = keys;
  std::vector<ty_chunk_value_t> v;
  for (char i = 0; i < 4; i++) {
    ptr.push_back(pointer(TY_CHUNK_EXT_TAG, TY_CHUNK_EXT_LEN, i));
  }
  for (size_t i = 0; i < 4; i++) {
    std::string &k = cut[1 + i % 2];
    k.resize(TY_CHUNK_MINMAX_MAX);
    v.push_back({ptr[i], false, k, ty_chunk_key_hash(keys[1 + i % 2])});
  }
  v.push_back({d[0], false, {}, 0});
  REQUIRE(ty_chunk_build(column(type_text), v, ext) == 0);
  CHECK(whole.sketch == sketch_of(keys));
  CHECK(ext.sketch == whole.sketch);
}
