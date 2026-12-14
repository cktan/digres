/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_annex.cc -- the annex of a column store table's RG version
 * (src/col/annex.cc, ../../COLANNEX_PLAN.md): the annex pointer, and
 * the tuple codec's handling of it.
 */

#include "doctest.h"

#include "sm1.h"
#include "sm2.h"

#include <optional>
#include <string>
#include <vector>

namespace {

/* A schema of k int4 and a text. */
const std::vector<sm2::attribute_t> &schema() {
  static const std::vector<sm2::attribute_t> s = {
      {&sm2::type_int4, -1, false, std::nullopt},
      {&sm2::type_text, -1, false, std::nullopt}};
  return s;
}

/* Encode the row (k, v), v a varlena as it is, into tuple: 0 or -1. */
int encode(int32_t k, const std::string &v, std::string &tuple) {
  sm2::datum_t d[2] = {sm2::datum_from_int32(k), sm2::datum_from_ptr(v.data())};
  bool null[2] = {false, false};
  return sm2::tup_encode(schema(), d, null, tuple);
}

/* The text attribute of tuple, as the tuple holds it. */
std::string held(std::string_view tuple) {
  sm2::datum_t val;
  bool isnull;
  REQUIRE_MESSAGE(sm2::tup_decode(schema(), tuple, 1, val, isnull) == 0,
                  sm1::errmsg());
  REQUIRE_FALSE(isnull);
  std::string_view v;
  REQUIRE(sm2::datum_bytes(&sm2::type_text, -1, val, v) == 0);
  return std::string(v);
}

} // namespace

// Verify an annex pointer has its form, and parses back to what made it.
// 1. Make the pointer of a 5,000,000-byte value at address 0 of
//    (rg_id 7, ver 0): it is annex_ptr_len bytes, begins with
//    varlena_toast and annex_tag, and holds each field where
//    ../../COLANNEX_PLAN.md §1 puts it.
// 2. It parses back to every field, the largest values too.
// 3. It is no TOAST pointer, and a TOAST pointer is no annex pointer.
// 4. A plain varlena, a pointer cut short or made longer, and one of
//    another vartag do not parse.
TEST_CASE("an annex pointer has its form, and parses back") {
  // 1. The form.
  sm2::annex_ptr_t p{5000000, 9, 7, 0, 0}, q{};
  std::string v = sm2::make_annex_ptr(p);
  REQUIRE(v.size() == sm2::annex_ptr_len);
  CHECK(v[0] == sm2::varlena_toast);
  CHECK(static_cast<uint8_t>(v[1]) == sm2::annex_tag);
  CHECK(v.substr(2, 4) == std::string("\x40\x4b\x4c\x00", 4));
  CHECK(v.substr(14, 8) == std::string("\x07\0\0\0\0\0\0\0", 8));
  CHECK(v[22] == 0);
  CHECK(v.substr(23, 8) == std::string(8, '\0'));
  // 2. Back, with the largest values.
  REQUIRE(sm2::parse_annex_ptr(v, q));
  CHECK(q.size == 5000000);
  CHECK(q.storeid == 9);
  CHECK(q.rg_id == 7);
  CHECK(q.ver == 0);
  CHECK(q.address == 0);
  sm2::annex_ptr_t big{UINT32_MAX, UINT64_MAX, UINT64_MAX - 1, 3,
                       (uint64_t{1} << 32) + 5};
  REQUIRE(sm2::parse_annex_ptr(sm2::make_annex_ptr(big), q));
  CHECK(q.size == UINT32_MAX);
  CHECK(q.storeid == UINT64_MAX);
  CHECK(q.rg_id == UINT64_MAX - 1);
  CHECK(q.ver == 3);
  CHECK(q.address == (uint64_t{1} << 32) + 5);
  // 3. Not a TOAST pointer, nor the other way.
  sm2::toast_ptr_t t{};
  CHECK(sm2::varlena_is_toast(v));
  CHECK_FALSE(sm2::parse_toast_ptr(v, t));
  CHECK_FALSE(sm2::parse_annex_ptr(sm2::make_toast_ptr({100, 9, 1}), q));
  // 4. Not pointers.
  CHECK_FALSE(sm2::parse_annex_ptr(sm2::make_varlena("abc"), q));
  CHECK_FALSE(sm2::parse_annex_ptr(v.substr(0, 30), q));
  CHECK_FALSE(sm2::parse_annex_ptr(v + "x", q));
  std::string other = v;
  other[1] = 0x42;
  CHECK_FALSE(sm2::parse_annex_ptr(other, q));
}

// Verify the tuple codec stores an annex pointer as it is, beside a
// TOAST pointer and a plain value, and refuses a vartag not sm2's.
// 1. A tuple of an annex pointer encodes; tup_decode gives the
//    pointer back, all annex_ptr_len bytes; tup_check accepts it.
// 2. The same with a TOAST pointer, and with a plain value.
// 3. A pointer of vartag 0x42 is refused with SM_ERR_INVALID.
TEST_CASE("the tuple codec stores an annex pointer as it is") {
  std::string v = sm2::make_annex_ptr({3000, 9, 7, 1, 5000004});
  std::string tuple;
  // 1. An annex pointer.
  REQUIRE_MESSAGE(encode(1, v, tuple) == 0, sm1::errmsg());
  CHECK(held(tuple) == v);
  CHECK(sm2::tup_check(schema(), tuple) == 0);
  // 2. A TOAST pointer; a plain value.
  std::string t = sm2::make_toast_ptr({3000, 9, 42});
  REQUIRE_MESSAGE(encode(2, t, tuple) == 0, sm1::errmsg());
  CHECK(held(tuple) == t);
  CHECK(sm2::tup_check(schema(), tuple) == 0);
  std::string plain = sm2::make_varlena("short");
  REQUIRE_MESSAGE(encode(3, plain, tuple) == 0, sm1::errmsg());
  CHECK(held(tuple) == plain);
  // 3. Not sm2's.
  std::string other = v;
  other[1] = 0x42;
  CHECK(encode(4, other, tuple) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}
