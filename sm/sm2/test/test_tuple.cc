/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_tuple.cc -- the tuple codec (TUPLE.md §10, TYPE.md §9
 * step 3): its bytes, its round trip, the schema changes it must
 * survive, and the tuples it must refuse. No database is involved:
 * the codec touches sm1 nowhere.
 */

#include "datums.h"
#include "doctest.h"
#include "gen.h"

#include "sm1.h"
#include "sm2.h"

#include <algorithm>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace {

/* An attribute of type, live, null when missing. */
sm2::attribute_t attr(const sm2::type_t &type, int32_t typmod = -1) {
  return {&type, typmod, false, std::nullopt};
}

/* A varlena holding datum: how a variable-width datum is stored. */
std::string vl(std::string_view datum) { return sm2::make_varlena(datum); }

/* datum as the codec takes attribute a's: a varlena if variable. */
std::string codec_form(const sm2::attribute_t &a, const std::string &datum) {
  return sm2::datum_width(a.type, a.typmod) < 0 ? vl(datum) : datum;
}

/* row, in codec form, as the Datums tup_encode takes: they point into it. */
values_t datums_of(const std::vector<sm2::attribute_t> &schema,
                   const std::vector<std::optional<std::string>> &row) {
  return values_of(types_of(schema), row, false);
}

/* Encode row under schema; it must encode. */
std::string encode(const std::vector<sm2::attribute_t> &schema,
                   const std::vector<std::optional<std::string>> &row) {
  values_t v = datums_of(schema, row);
  std::string tuple;
  REQUIRE_MESSAGE(sm2::tup_encode(schema, v.d(), v.null(), tuple) == 0,
                  sm1::errmsg());
  return tuple;
}

/* Every attribute of tuple under schema, as owned strings. */
std::vector<std::optional<std::string>>
deform(const std::vector<sm2::attribute_t> &schema, std::string_view tuple) {
  std::vector<std::optional<std::string>> out;
  REQUIRE_MESSAGE(bytes_of(schema, tuple, out) == 0, sm1::errmsg());
  return out;
}

/*
 * Attribute k of tuple under desc, as deform gives it; returns
 * what tup_decode does.
 */
int decode_bytes(const sm2::tup_desc_t &desc, std::string_view tuple, size_t k,
                 std::optional<std::string> &out) {
  sm2::datum_t v;
  bool isnull;
  out.reset();
  if (sm2::tup_decode(desc, tuple, k, v, isnull) != 0) {
    return -1;
  }
  if (isnull) {
    return 0;
  }
  std::string_view b;
  if (sm2::datum_bytes(desc.schema[k].type, desc.schema[k].typmod, v, b) != 0) {
    return -1;
  }
  out = std::string(b);
  return 0;
}

/* tuple's bytes in hex, for the golden tests' messages. */
std::string hex(std::string_view s) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (unsigned char c : s) {
    out += digits[c >> 4];
    out += digits[c & 15];
  }
  return out;
}

} // namespace

TEST_CASE("a tuple's bytes are the layout TUPLE.md §11 fixes") {
  // Pin the format with two golden tuples, so a change to it is a
  // change to this test.
  // 1. (int4 7, text "hi", int8 null, bool true): the header, 4
  //    attributes and the bit 0x8000 for a null, little-endian; the
  //    bitmap, 0x04 for attribute 2; then the fixed
  //    part in schema order -- the int4, the text's slot, 18, where
  //    its varlena starts in the tuple, 8 bytes of zeros for the null
  //    int8, and the bool -- then "hi" as a varlena with PostgreSQL's
  //    1-byte header, (3 << 1) | 1.
  // 2. (int4 7, text ""): no nulls, so no bitmap; the text's slot
  //    is 8, and an empty text is its header alone, 0x03.
  std::vector<sm2::attribute_t> schema = {
      attr(sm2::type_int4), attr(sm2::type_text), attr(sm2::type_int8),
      attr(sm2::type_bool)};
  std::string t = encode(
      schema, {le(int32_t{7}), vl("hi"), std::nullopt, std::string(1, '\1')});
  CHECK(hex(t) == "048004"
                  "07000000"
                  "1200"
                  "0000000000000000"
                  "01"
                  "076869");
  std::vector<sm2::attribute_t> two = {attr(sm2::type_int4),
                                       attr(sm2::type_text)};
  t = encode(two, {le(int32_t{7}), vl("")});
  CHECK(hex(t) == "0200"
                  "07000000"
                  "0800"
                  "03");
}

TEST_CASE("every tuple round trips, and any one column decodes alone") {
  // Verify the codec by property, from test_seed(), over random
  // schemas of every type, decimal at both widths.
  // 1. Every row, nulls included, encodes, and tup_deform gives
  //    it back.
  // 2. tup_decode of each attribute alone agrees with deform.
  // 3. A row with no nulls carries no null bitmap: its has-nulls
  //    flag is clear.
  INFO("seed ", test_seed());
  std::mt19937_64 rng(test_seed());
  const std::vector<typed_t> &types = all_types();
  for (int round = 0; round < 300; round++) {
    std::vector<sm2::attribute_t> schema;
    for (size_t n = 1 + rng() % 12; n > 0; n--) {
      const typed_t &t = types[rng() % types.size()];
      schema.push_back({t.type, t.typmod, false, std::nullopt});
    }
    for (int r = 0; r < 20; r++) {
      std::vector<std::optional<std::string>> row;
      bool any_null = false;
      for (const auto &a : schema) {
        if (rng() % 4 == 0) {
          row.push_back(std::nullopt);
          any_null = true;
        } else {
          row.push_back(codec_form(a, gen_datum({a.type, a.typmod}, rng)));
        }
      }
      std::string tuple = encode(schema, row);
      CHECK(deform(schema, tuple) == row);
      for (size_t i = 0; i < schema.size(); i++) {
        std::optional<std::string> d;
        REQUIRE(decode_bytes(schema, tuple, i, d) == 0);
        CHECK(d.has_value() == row[i].has_value());
        if (d && row[i]) {
          CHECK(*d == *row[i]);
        }
      }
      CHECK(((tuple[1] & 0x80) != 0) == any_null);
    }
  }
}

TEST_CASE("a by-value datum is sign-extended, as PostgreSQL's is") {
  // Verify a datum built here is bit for bit PostgreSQL's.
  // 1. A negative int2, int4 and date, and a float4 whose bits have
  //    the top one set, each make a datum with every upper bit set:
  //    what Int16GetDatum and Int32GetDatum give. A positive one,
  //    and a bool, have them clear. An int8 is its own 8 bytes.
  // 2. A row of them, encoded and deformed, gives back the same
  //    datums, whole: deforming extends as building does.
  // 3. Each still reads as the value it was made from.
  const sm2::datum_t ones = ~sm2::datum_t{0};
  CHECK(sm2::datum_from_int16(-1) == ones);
  CHECK(sm2::datum_from_int32(-1) == ones);
  CHECK(sm2::datum_from_int32(-2) == ones - 1);
  CHECK(sm2::datum_from_int16(7) == sm2::datum_t{7});
  CHECK(sm2::datum_from_int32(7) == sm2::datum_t{7});
  CHECK(sm2::datum_from_bool(true) == sm2::datum_t{1});
  CHECK(sm2::datum_from_int64(-1) == ones);
  // -1.5f is 0xbfc00000: its bits as an int4 are negative.
  CHECK(sm2::datum_from_float(-1.5f) == sm2::datum_t{0xffffffffbfc00000ULL});
  CHECK(sm2::datum_from_float(1.5f) == sm2::datum_t{0x3fc00000ULL});

  // The layout views its columns: they are kept alive beside it.
  std::vector<sm2::attribute_t> cols = {
      attr(sm2::type_int2),   attr(sm2::type_int4), attr(sm2::type_date),
      attr(sm2::type_float4), attr(sm2::type_bool), attr(sm2::type_int8),
      attr(sm2::type_int4)};
  sm2::tup_desc_t schema(cols);
  sm2::datum_t in[7] = {
      sm2::datum_from_int16(-3),  sm2::datum_from_int32(-4),
      sm2::datum_from_int32(-5),  sm2::datum_from_float(-1.5f),
      sm2::datum_from_bool(true), sm2::datum_from_int64(-6),
      sm2::datum_from_int32(8)};
  bool isnull[7] = {false, false, false, false, false, false, false};
  std::string t;
  REQUIRE_MESSAGE(sm2::tup_encode(schema, in, isnull, t) == 0,
                  std::string(sm1::errmsg()));
  sm2::datum_t out[7];
  bool out_null[7];
  REQUIRE(sm2::tup_deform(schema, t, out, out_null) == 0);
  for (int i = 0; i < 7; i++) {
    CAPTURE(i);
    CHECK(out[i] == in[i]);
  }
  CHECK(sm2::datum_to_int16(out[0]) == -3);
  CHECK(sm2::datum_to_int32(out[1]) == -4);
  CHECK(sm2::datum_to_float(out[3]) == -1.5f);
  CHECK(sm2::datum_to_int64(out[5]) == -6);
}

TEST_CASE("a tuple is at most 65535 bytes, so its slots are 2 bytes") {
  // Verify the tuple length limit, which is what keeps every slot
  // at 2 bytes.
  // 1. A tuple of exactly 65535 bytes -- a 2-byte header, the
  //    bytea's slot and the int4, 6 bytes, and a 65523-byte bytea
  //    with its 4-byte header -- encodes with no flag set and
  //    round trips.
  // 2. One byte more fails with SM_ERR_ROWTOOLONG and leaves the
  //    tuple as it was.
  // 3. A reader refuses, as corrupt, a tuple past 65535 bytes and
  //    one with a reserved bit of its header set.
  std::vector<sm2::attribute_t> schema = {attr(sm2::type_bytea),
                                          attr(sm2::type_int4)};
  std::vector<std::optional<std::string>> row = {vl(std::string(65523, 'x')),
                                                 le(int32_t{-1})};
  std::string t = encode(schema, row);
  CHECK(t.size() == sm2::max_tup_len);
  CHECK(hex(t.substr(0, 2)) == "0200");
  CHECK(deform(schema, t) == row);

  row[0] = vl(std::string(65524, 'x'));
  values_t over = datums_of(schema, row);
  std::string kept = "keep";
  CHECK(sm2::tup_encode(schema, over.d(), over.null(), kept) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_ROWTOOLONG);
  CHECK(kept == "keep");

  std::vector<std::optional<std::string>> views;
  CHECK(bytes_of(schema, t + "x", views) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  std::string flagged = t;
  flagged[1] = 0x20;
  CHECK(bytes_of(schema, flagged, views) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
}

TEST_CASE("a row reads on after ADD COLUMN, as null or its missing value") {
  // Verify natts: columns appended after a row was written.
  // 1. A row written under (int4, text) reads under a schema with
  //    two more attributes: its own two, then std::nullopt for the
  //    one added with no value, then the other's missing value.
  // 2. tup_decode of an added attribute says the same.
  std::vector<sm2::attribute_t> before = {attr(sm2::type_int4),
                                          attr(sm2::type_text)};
  std::string t = encode(before, {le(int32_t{3}), vl("row")});
  std::vector<sm2::attribute_t> after = before;
  after.push_back(attr(sm2::type_int8));
  after.push_back({&sm2::type_int4, -1, false, le(int32_t{42})});
  std::vector<std::optional<std::string>> want = {
      le(int32_t{3}), vl("row"), std::nullopt, le(int32_t{42})};
  CHECK(deform(after, t) == want);
  std::optional<std::string> d;
  REQUIRE(decode_bytes(after, t, 3, d) == 0);
  REQUIRE(d);
  CHECK(*d == le(int32_t{42}));
  REQUIRE(decode_bytes(after, t, 2, d) == 0);
  CHECK_FALSE(d);
}

TEST_CASE("a dropped column keeps its place and reads as null") {
  // Verify DROP COLUMN.
  // 1. A row written while (int4, text, int4) were all live reads
  //    under the schema with the text dropped: the text as
  //    std::nullopt, the int4s unmoved.
  // 2. A new row stores the dropped attribute as null; a value
  //    for it is SM_ERR_INVALID.
  std::vector<sm2::attribute_t> live = {
      attr(sm2::type_int4), attr(sm2::type_text), attr(sm2::type_int4)};
  std::string old = encode(live, {le(int32_t{1}), vl("gone"), le(int32_t{2})});
  std::vector<sm2::attribute_t> dropped = live;
  dropped[1].dropped = true;
  std::vector<std::optional<std::string>> want = {le(int32_t{1}), std::nullopt,
                                                  le(int32_t{2})};
  CHECK(deform(dropped, old) == want);
  std::string fresh =
      encode(dropped, {le(int32_t{1}), std::nullopt, le(int32_t{2})});
  CHECK(deform(dropped, fresh) == want);
  std::string ignored;
  const std::vector<std::optional<std::string>> three = {
      le(int32_t{1}), vl("x"), le(int32_t{2})};
  values_t with_value = datums_of(dropped, three);
  CHECK(sm2::tup_encode(dropped, with_value.d(), with_value.null(), ignored) ==
        -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

TEST_CASE("a malformed tuple is refused as corrupt") {
  // Verify the checks tup_deform makes on the whole tuple, and the
  // narrower ones tup_decode makes on what it reads.
  // 1. Every proper prefix of a valid tuple, and the tuple with a
  //    byte added, is SM_ERR_CORRUPT to deform: the parts must fit
  //    exactly. Decoding the last attribute, whose varlena ends
  //    the tuple, refuses every prefix too.
  // 2. A reserved bit, or more attributes than the schema has, is
  //    refused by both, whichever attribute is decoded.
  // 3. A slot that does not point to its varlena -- a byte on, or
  //    back into the fixed part, at a byte that reads as a varlena
  //    header -- and a varlena that is a TOAST pointer or
  //    compressed, which sm2 cannot read yet, are refused by deform
  //    and by decoding that attribute.
  // 4. A varlena whose header claims a byte too many is refused by
  //    deform; decode, which does not check the slots after it,
  //    reads it as it claims.
  std::vector<sm2::attribute_t> schema = {
      attr(sm2::type_int4), attr(sm2::type_text), attr(sm2::type_int8),
      attr(sm2::type_bytea)};
  std::string good =
      encode(schema, {le(int32_t{7}), vl("abc"), std::nullopt, vl("de")});
  std::vector<std::optional<std::string>> out;
  std::optional<std::string> d;
  // Refused by deform, and by decoding attribute k, if one is named.
  auto refused = [&](std::string_view t, std::optional<size_t> k) {
    CAPTURE(hex(t));
    CHECK(bytes_of(schema, t, out) == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
    if (k) {
      CAPTURE(*k);
      CHECK(decode_bytes(schema, t, *k, d) == -1);
      CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
    }
  };
  for (size_t n = 0; n < good.size(); n++) {
    refused(good.substr(0, n), 3);
  }
  refused(good + "!", std::nullopt);
  std::string bad = good;
  bad[1] = static_cast<char>(bad[1] | 0x40);
  for (size_t k = 0; k < schema.size(); k++) {
    refused(bad, k);
  }
  bad = good;
  bad[1] = static_cast<char>(bad[1] | 0x20);
  refused(bad, 0);
  bad = good;
  bad[0] = 5; // natts past the schema's 4
  refused(bad, 0);
  // The fixed part follows the 3-byte header and bitmap: the int4,
  // then the text's slot, 19, where "abc" starts, just past the
  // fixed part's 16 bytes. Point it a byte further on.
  bad = good;
  size_t slot = 3 + 4;
  REQUIRE(bad[slot] == 19);
  bad[slot] = 20;
  refused(bad, 1);
  // Back to byte 3, the int4 7: 0x07 is a 1-byte header of 3.
  bad = good;
  REQUIRE(bad[3] == '\x07');
  bad[slot] = 3;
  refused(bad, 1);
  // The first varlena, "abc" with header 0x09: make it a TOAST
  // pointer, a compressed 4-byte header, and a 1-byte header one
  // byte too long.
  size_t first = 19;
  REQUIRE(good[first] == '\x09');
  for (char h : {sm2::varlena_toast, '\x02'}) {
    bad = good;
    bad[first] = h;
    refused(bad, 1);
  }
  bad = good;
  bad[first] = '\x0b';
  refused(bad, std::nullopt);
  REQUIRE(decode_bytes(schema, bad, 1, d) == 0);
  CHECK(d == std::string_view(bad).substr(first, 5));
}

TEST_CASE("deforming the first n attributes reads only them") {
  // Verify tup_deform of a prefix: it gives what a whole deform
  // does for those attributes, and checks only what it reads.
  // 1. Over random schemas and rows, from test_seed(), deforming
  //    the first n, for every n, gives the row's first n.
  // 2. A flaw past the prefix -- the last varlena made a TOAST
  //    pointer, or a byte added past the tuple's end -- fails a
  //    whole deform, and not one of the first three attributes.
  // 3. A flaw within the prefix, the text's slot pointing a byte
  //    on, fails it as corrupt.
  // 4. More outputs than the schema has, or an isnull of another
  //    size than datums, is SM_ERR_INVALID.
  INFO("seed ", test_seed());
  std::mt19937_64 rng(test_seed());
  const std::vector<typed_t> &types = all_types();
  std::vector<std::optional<std::string>> out;
  for (int round = 0; round < 100; round++) {
    std::vector<sm2::attribute_t> schema;
    for (size_t n = 1 + rng() % 12; n > 0; n--) {
      const typed_t &t = types[rng() % types.size()];
      schema.push_back({t.type, t.typmod, false, std::nullopt});
    }
    std::vector<std::optional<std::string>> row;
    for (const auto &a : schema) {
      row.push_back(rng() % 4 == 0
                        ? std::nullopt
                        : std::optional(codec_form(
                              a, gen_datum({a.type, a.typmod}, rng))));
    }
    std::string tuple = encode(schema, row);
    for (size_t n = 0; n <= schema.size(); n++) {
      CAPTURE(n);
      REQUIRE(bytes_of(schema, tuple, out, n) == 0);
      CHECK(out == std::vector(row.begin(), row.begin() + n));
    }
  }

  // The tuple of the malformed case above: "de" is its last
  // varlena, at byte 23, and the text's slot is at byte 7.
  std::vector<sm2::attribute_t> schema = {
      attr(sm2::type_int4), attr(sm2::type_text), attr(sm2::type_int8),
      attr(sm2::type_bytea)};
  std::string good =
      encode(schema, {le(int32_t{7}), vl("abc"), std::nullopt, vl("de")});
  REQUIRE(good[23] == '\x07');
  std::string bad = good;
  bad[23] = sm2::varlena_toast;
  for (const std::string &t : {bad, good + "!"}) {
    CAPTURE(hex(t));
    CHECK(bytes_of(schema, t, out) == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
    REQUIRE(bytes_of(schema, t, out, 3) == 0);
    CHECK(out == std::vector<std::optional<std::string>>{
                     le(int32_t{7}), vl("abc"), std::nullopt});
  }
  bad = good;
  REQUIRE(bad[7] == 19);
  bad[7] = 20;
  CHECK(bytes_of(schema, bad, out, 2) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);

  sm2::tup_desc_t desc(schema);
  sm2::datum_t d[5];
  bool nulls[5];
  CHECK(sm2::tup_deform(desc, good, d, nulls) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm2::tup_deform(desc, good, std::span<sm2::datum_t>(d, 2),
                        std::span<bool>(nulls, 3)) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

TEST_CASE("a tuple read in steps gives what one deform does") {
  // Verify tup_read: attributes read in steps, each step resuming
  // where the last stopped, are those tup_deform gives whole, and
  // each step checks only the attributes it reads.
  // 1. Over random schemas and rows, from test_seed(), read in
  //    random steps; the datums equal tup_deform's.
  // 2. A step to where the reader already is reads nothing. Then
  //    tup_read_cols of a random list gives those attributes, and
  //    writes no other place.
  // 3. The text's slot pointing a byte on: the step to attribute 1
  //    reads, the step over the text fails as corrupt, and the
  //    reader stays where it was.
  // 4. A step past the schema, or into outputs too short, is
  //    SM_ERR_INVALID.
  INFO("seed ", test_seed());
  std::mt19937_64 rng(test_seed());
  const std::vector<typed_t> &types = all_types();
  for (int round = 0; round < 100; round++) {
    std::vector<sm2::attribute_t> schema;
    for (size_t n = 1 + rng() % 12; n > 0; n--) {
      const typed_t &t = types[rng() % types.size()];
      schema.push_back({t.type, t.typmod, false, std::nullopt});
    }
    std::vector<std::optional<std::string>> row;
    for (const auto &a : schema) {
      row.push_back(rng() % 4 == 0
                        ? std::nullopt
                        : std::optional(codec_form(
                              a, gen_datum({a.type, a.typmod}, rng))));
    }
    std::string tuple = encode(schema, row);
    sm2::tup_desc_t desc(schema);
    size_t n = schema.size();
    std::vector<sm2::datum_t> whole(n), stepped(n);
    std::unique_ptr<bool[]> whole_null(new bool[n]), stepped_null(new bool[n]);
    REQUIRE(sm2::tup_deform(desc, tuple, whole, {whole_null.get(), n}) == 0);
    sm2::tup_reader_t r;
    REQUIRE(sm2::tup_read_begin(desc, tuple, r) == 0);
    while (r.next < n) {
      size_t to = r.next + 1 + rng() % (n - r.next);
      CAPTURE(to);
      REQUIRE(sm2::tup_read(r, to, stepped, {stepped_null.get(), n}) == 0);
      REQUIRE(r.next == to);
    }
    for (size_t i = 0; i < n; i++) {
      CAPTURE(i);
      CHECK(stepped_null[i] == whole_null[i]);
      if (!whole_null[i]) {
        CHECK(stepped[i] == whole[i]);
      }
    }
    // 2. Nothing left to read.
    REQUIRE(sm2::tup_read(r, n, stepped, {stepped_null.get(), n}) == 0);
    CHECK(r.next == n);
    std::vector<uint32_t> cols;
    for (size_t i = 0; i < n; i++) {
      if (rng() % 3 == 0) {
        cols.push_back(static_cast<uint32_t>(i));
      }
    }
    const sm2::datum_t untouched = 0x5A5A;
    std::vector<sm2::datum_t> listed(n, untouched);
    std::unique_ptr<bool[]> listed_null(new bool[n]());
    REQUIRE(sm2::tup_read_cols(r, cols, listed, {listed_null.get(), n}) == 0);
    for (size_t i = 0; i < n; i++) {
      CAPTURE(i);
      if (!std::binary_search(cols.begin(), cols.end(), i)) {
        CHECK(listed[i] == untouched);
        CHECK_FALSE(listed_null[i]);
        continue;
      }
      CHECK(listed_null[i] == whole_null[i]);
      if (!whole_null[i]) {
        CHECK(listed[i] == whole[i]);
      }
    }
  }

  // 3. The tuple of the prefix test above: the text's slot is at
  // byte 7.
  std::vector<sm2::attribute_t> schema = {
      attr(sm2::type_int4), attr(sm2::type_text), attr(sm2::type_int8),
      attr(sm2::type_bytea)};
  std::string bad =
      encode(schema, {le(int32_t{7}), vl("abc"), std::nullopt, vl("de")});
  REQUIRE(bad[7] == 19);
  bad[7] = 20;
  sm2::tup_desc_t desc(schema);
  sm2::datum_t d[4];
  bool nulls[4];
  sm2::tup_reader_t r;
  REQUIRE(sm2::tup_read_begin(desc, bad, r) == 0);
  REQUIRE(sm2::tup_read(r, 1, d, nulls) == 0);
  CHECK(sm2::datum_to_int32(d[0]) == 7);
  CHECK(sm2::tup_read(r, 2, d, nulls) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  CHECK(r.next == 1);

  // 4. Past the schema, and outputs shorter than the step.
  CHECK(sm2::tup_read(r, 5, d, nulls) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm2::tup_read(r, 3, std::span<sm2::datum_t>(d, 2), nulls) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

TEST_CASE("the codec refuses arguments that do not fit the schema") {
  // Verify tup_encode and tup_decode's SM_ERR_INVALID cases.
  // 1. Fewer datums than attributes leaves the tuple as it was.
  // 2. A variable datum with a null pointer, a TOAST pointer, or a
  //    compressed one. (A datum_t has no length, so a datum of the
  //    wrong width, or a varlena longer than its buffer, cannot be
  //    told; the header is trusted, as in PostgreSQL.)
  // 3. A decimal64 attribute with a typmod decimal64 refuses.
  // 4. An ordinal past the schema.
  std::vector<sm2::attribute_t> schema = {attr(sm2::type_int4),
                                          attr(sm2::type_text)};
  std::string tuple = "keep";
  sm2::datum_t one[1] = {sm2::datum_from_int32(1)};
  bool no[2] = {false, false};
  CHECK(sm2::tup_encode(schema, one, std::span<const bool>(no, 1), tuple) ==
        -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(tuple == "keep");
  // A variable datum must be a varlena this codec can store.
  std::string toast(1, sm2::varlena_toast);
  std::string compressed("\x12\0\0\0", 4);
  const char *bad_ptrs[] = {nullptr, toast.data(), compressed.data()};
  for (const char *v : bad_ptrs) {
    sm2::datum_t row[2] = {sm2::datum_from_int32(1), sm2::datum_from_ptr(v)};
    CHECK(sm2::tup_encode(schema, row, no, tuple) == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  }
  CHECK(tuple == "keep");
  std::vector<sm2::attribute_t> bad_typmod = {attr(sm2::type_decimal64, 3)};
  sm2::datum_t d8[1] = {sm2::datum_from_int64(1)};
  CHECK(sm2::tup_encode(bad_typmod, d8, std::span<const bool>(no, 1), tuple) ==
        -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  std::string good = encode(schema, {le(int32_t{1}), vl("t")});
  std::optional<std::string> d;
  CHECK(decode_bytes(schema, good, 2, d) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

TEST_CASE("a varlena is PostgreSQL's, in its shortest form") {
  // Verify the varlena helpers of sm2.h against PostgreSQL's
  // little-endian headers (varatt.h).
  // 1. Up to 126 bytes take the 1-byte header, (len << 1) | 1, the
  //    length counting the header: "abc" is 09 61 62 63, and 126
  //    bytes start ff.
  // 2. 127 bytes and more take the 4-byte header, len << 2: 127
  //    bytes start 0c 02 00 00, and 200 bytes 30 03 00 00.
  // 3. varlena_payload takes either header off; varlena_is_toast
  //    is true only for PostgreSQL's TOAST pointer byte, 0x01.
  // 4. The codec stores a 4-byte header on short data in the
  //    1-byte form.
  std::string v = sm2::make_varlena("abc");
  CHECK(hex(v) == "09616263");
  CHECK(sm2::varlena_payload(v) == "abc");
  CHECK(hex(sm2::make_varlena(std::string(126, 'x'))).substr(0, 2) == "ff");
  CHECK(hex(sm2::make_varlena(std::string(127, 'x'))).substr(0, 8) ==
        "0c020000");
  std::string long_v = sm2::make_varlena(std::string(200, 'y'));
  CHECK(hex(long_v.substr(0, 4)) == "30030000");
  CHECK(sm2::varlena_payload(long_v) == std::string(200, 'y'));
  CHECK_FALSE(sm2::varlena_is_toast(v));
  CHECK(sm2::varlena_is_toast(std::string(1, sm2::varlena_toast)));
  CHECK_FALSE(sm2::varlena_is_toast(""));
  std::vector<sm2::attribute_t> schema = {attr(sm2::type_text)};
  std::string four("\x1c\0\0\0abc", 7);
  CHECK(sm2::varlena_payload(four) == "abc");
  std::string t = encode(schema, {four});
  CHECK(deform(schema, t) ==
        std::vector<std::optional<std::string>>{sm2::make_varlena("abc")});
}

TEST_CASE(
    "tuples encode, deform, and decode via PostgreSQL datum_t and isnull") {
  // Verify the datum_t form of the codec writes the same layout
  // and reads back what it wrote, by value and by reference.
  // 1. Encode an int4, a text, a null int8 and a bool, and check
  //    the bytes.
  // 2. Deform it back into Datums and null flags.
  // 3. Decode each attribute on its own.
  // 4. Read an attribute added after the row as its missing
  //    value, by deform and by decode.
  std::vector<sm2::attribute_t> schema = {
      attr(sm2::type_int4), attr(sm2::type_text), attr(sm2::type_int8),
      attr(sm2::type_bool)};
  std::string vl_hi = vl("hi");
  sm2::datum_t datums[4] = {sm2::datum_from_int32(7),
                            sm2::datum_from_ptr(vl_hi.data()), 0,
                            sm2::datum_from_bool(true)};
  bool isnull[4] = {false, false, true, false};
  std::string t;
  REQUIRE(sm2::tup_encode(schema, datums, isnull, t) == 0);
  CHECK(hex(t) == "048004070000001200000000000000000001076869");

  // 2. Deform back to datum_t and isnull.
  sm2::datum_t out_d[4];
  bool out_null[4];
  REQUIRE(sm2::tup_deform(schema, t, out_d, out_null) == 0);
  CHECK_FALSE(out_null[0]);
  CHECK(sm2::datum_to_int32(out_d[0]) == 7);
  CHECK_FALSE(out_null[1]);
  const char *text_ptr = reinterpret_cast<const char *>(out_d[1]);
  CHECK(sm2::varlena_payload(std::string_view(text_ptr, 3)) == "hi");
  CHECK(out_null[2]);
  CHECK_FALSE(out_null[3]);
  CHECK(sm2::datum_to_bool(out_d[3]) == true);

  // 3. Decode each attribute individually.
  sm2::datum_t val;
  bool is_null;
  REQUIRE(sm2::tup_decode(schema, t, 0, val, is_null) == 0);
  CHECK_FALSE(is_null);
  CHECK(sm2::datum_to_int32(val) == 7);

  REQUIRE(sm2::tup_decode(schema, t, 1, val, is_null) == 0);
  CHECK_FALSE(is_null);
  CHECK(sm2::varlena_payload(
            std::string_view(reinterpret_cast<const char *>(val), 3)) == "hi");

  REQUIRE(sm2::tup_decode(schema, t, 2, val, is_null) == 0);
  CHECK(is_null);

  REQUIRE(sm2::tup_decode(schema, t, 3, val, is_null) == 0);
  CHECK_FALSE(is_null);
  CHECK(sm2::datum_to_bool(val) == true);

  // 4. Missing attribute decoding.
  std::string missing_val = le(int64_t{9999});
  std::vector<sm2::attribute_t> expanded = schema;
  expanded.push_back({&sm2::type_int8, -1, false, missing_val});

  sm2::datum_t exp_d[5];
  bool exp_null[5];
  REQUIRE(sm2::tup_deform(expanded, t, exp_d, exp_null) == 0);
  CHECK_FALSE(exp_null[4]);
  CHECK(sm2::datum_to_int64(exp_d[4]) == 9999);

  REQUIRE(sm2::tup_decode(expanded, t, 4, val, is_null) == 0);
  CHECK_FALSE(is_null);
  CHECK(sm2::datum_to_int64(val) == 9999);
}

TEST_CASE("tup_check accepts what the codec writes, and nothing else") {
  // Verify tup_check refuses, as SM_ERR_INVALID, any tuple
  // tup_encode could not have written under the schema.
  // 1. An encoded tuple passes.
  // 2. Malformed bytes fail.
  // 3. A tuple with fewer attributes than the schema fails.
  // 4. A non-null value under a dropped attribute fails.
  // 5. A null passes, and fails with a byte of its entry not zero;
  //    a read does not look at the entry, and gives the null.
  std::vector<sm2::attribute_t> schema = {attr(sm2::type_int4),
                                          attr(sm2::type_text)};
  std::string vl_hi = vl("hi");
  sm2::datum_t datums[2] = {sm2::datum_from_int32(7),
                            sm2::datum_from_ptr(vl_hi.data())};
  bool isnull[2] = {false, false};
  std::string t;
  REQUIRE(sm2::tup_encode(schema, datums, isnull, t) == 0);
  CHECK(sm2::tup_check(schema, t) == 0);

  CHECK(sm2::tup_check(schema, "garbage") == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
  CHECK(sm2::tup_check(schema, t.substr(0, t.size() - 1)) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);

  std::vector<sm2::attribute_t> wider = schema;
  wider.push_back(attr(sm2::type_int8));
  CHECK(sm2::tup_check(wider, t) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);

  std::vector<sm2::attribute_t> dropped = schema;
  dropped[0].dropped = true;
  CHECK(sm2::tup_check(dropped, t) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);

  // The int4's entry follows the header and the bitmap.
  bool first_null[2] = {true, false};
  REQUIRE(sm2::tup_encode(schema, datums, first_null, t) == 0);
  CHECK(sm2::tup_check(schema, t) == 0);
  for (size_t at = 3; at < 7; at++) {
    CAPTURE(at);
    std::string bad = t;
    REQUIRE(bad[at] == '\0');
    bad[at] = 1;
    CHECK(sm2::tup_check(schema, bad) == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
    sm2::datum_t d;
    bool null;
    REQUIRE(sm2::tup_decode(schema, bad, 0, d, null) == 0);
    CHECK(null);
  }
}

TEST_CASE("a null keeps its place, so an attribute's offset is constant") {
  // Verify TUPLE.md §4: whichever attributes are null, each one that
  // is not has its entry at off[] past the fixed part's start.
  // 1. For a schema of each kind of attribute, and each set of nulls
  //    but the empty one, encode the row.
  // 2. The entry of each attribute not null has the bytes it has in
  //    the row with no nulls, a text's slot excepted, which moves
  //    with the bitmap and the varlenas; a null's is zeros.
  // 3. Two rows of 1,100 names, all null and all but one null, are
  //    past the length limit: a null counts toward it.
  std::vector<sm2::attribute_t> schema = {
      attr(sm2::type_bool), attr(sm2::type_int2), attr(sm2::type_text),
      attr(sm2::type_int4), attr(sm2::type_uuid), attr(sm2::type_int8)};
  std::vector<std::optional<std::string>> row = {
      std::string(1, '\1'), le(int16_t{-2}),      vl("abc"),
      le(int32_t{-4}),      std::string(16, 'u'), le(int64_t{-8})};
  const sm2::tup_desc_t desc(schema);
  const std::string whole = encode(schema, row);
  for (unsigned set = 1; set < 1u << schema.size(); set++) {
    CAPTURE(set);
    auto some = row;
    for (size_t i = 0; i < schema.size(); i++) {
      if (set >> i & 1) {
        some[i] = std::nullopt;
      }
    }
    const std::string t = encode(schema, some);
    CHECK(deform(schema, t) == some);
    for (size_t i = 0; i < schema.size(); i++) {
      CAPTURE(i);
      const size_t len = desc.off[i + 1] - desc.off[i];
      // The bitmap takes one byte, after the header.
      const std::string entry = t.substr(3 + desc.off[i], len);
      if (!some[i]) {
        CHECK(entry == std::string(len, '\0'));
      } else if (desc.width[i] > 0) {
        CHECK(entry == whole.substr(2 + desc.off[i], len));
      }
    }
  }

  std::vector<sm2::attribute_t> names(1100, attr(sm2::type_name));
  std::vector<sm2::datum_t> d(names.size());
  std::unique_ptr<bool[]> null(new bool[names.size()]);
  std::fill_n(null.get(), names.size(), true);
  std::string t;
  CHECK(sm2::tup_encode(names, d, {null.get(), names.size()}, t) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_ROWTOOLONG);
  const std::string name(64, 'n');
  d[7] = sm2::datum_from_ptr(name.data());
  null[7] = false;
  CHECK(sm2::tup_encode(names, d, {null.get(), names.size()}, t) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_ROWTOOLONG);
}

TEST_CASE("a tuple has at most 8191 attributes") {
  // Verify the count's limit, the header's 13 bits, which must not
  // reach its other bits.
  // 1. A row of 8191 bools, one of them null, round trips.
  // 2. One attribute more is SM_ERR_INVALID.
  for (size_t n : {sm2::max_natts, sm2::max_natts + 1}) {
    CAPTURE(n);
    std::vector<sm2::attribute_t> schema(n, attr(sm2::type_bool));
    const sm2::tup_desc_t desc(schema);
    std::vector<sm2::datum_t> d(n, sm2::datum_from_bool(true)), out(n);
    std::unique_ptr<bool[]> null(new bool[n]()), out_null(new bool[n]);
    null[300] = true;
    std::string t;
    if (n > sm2::max_natts) {
      CHECK(sm2::tup_encode(desc, d, {null.get(), n}, t) == -1);
      CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
      continue;
    }
    REQUIRE(sm2::tup_encode(desc, d, {null.get(), n}, t) == 0);
    REQUIRE(sm2::tup_deform(desc, t, out, {out_null.get(), n}) == 0);
    d[300] = 0;
    CHECK(out == d);
    CHECK(std::equal(null.get(), null.get() + n, out_null.get()));
  }
}

TEST_CASE("a row reads the same after columns are added and dropped") {
  // Verify each way to read a row under a later schema.
  // 1. Over random schemas and rows, from test_seed(): encode a row
  //    of the schema's first attributes, nulls among them.
  // 2. Read it under the whole schema, with some attributes dropped
  //    and each added one's missing value or none.
  // 3. A deform, a read in two steps and a decode of each attribute
  //    alone give the row's values, null for one dropped, and the
  //    missing values.
  INFO("seed ", test_seed());
  std::mt19937_64 rng(test_seed());
  const std::vector<typed_t> &types = all_types();
  for (int round = 0; round < 300; round++) {
    CAPTURE(round);
    std::vector<sm2::attribute_t> old, now;
    std::vector<std::optional<std::string>> row, want;
    const size_t n = 1 + rng() % 90, had = rng() % (n + 1);
    for (size_t i = 0; i < n; i++) {
      const typed_t &t = types[rng() % types.size()];
      sm2::attribute_t a{t.type, t.typmod, false, std::nullopt};
      std::optional<std::string> v;
      if (rng() % 4 != 0) {
        v = codec_form(a, gen_datum({a.type, a.typmod}, rng));
      }
      if (i < had) {
        old.push_back(a);
        row.push_back(v);
      } else {
        a.missing = v;
      }
      a.dropped = rng() % 5 == 0;
      now.push_back(a);
      want.push_back(a.dropped ? std::nullopt : v);
    }
    const std::string tuple = encode(old, row);
    const sm2::tup_desc_t desc(now);
    std::vector<std::optional<std::string>> out;
    REQUIRE_MESSAGE(bytes_of(now, tuple, out) == 0, sm1::errmsg());
    CHECK(out == want);

    std::vector<sm2::datum_t> d(n);
    std::unique_ptr<bool[]> null(new bool[n]);
    sm2::tup_reader_t reader;
    REQUIRE(sm2::tup_read_begin(desc, tuple, reader) == 0);
    REQUIRE(sm2::tup_read(reader, rng() % (n + 1), d, {null.get(), n}) == 0);
    REQUIRE(sm2::tup_read(reader, n, d, {null.get(), n}) == 0);
    for (size_t i = 0; i < n; i++) {
      CAPTURE(i);
      std::optional<std::string> alone;
      REQUIRE(decode_bytes(desc, tuple, i, alone) == 0);
      CHECK(alone == want[i]);
      REQUIRE(null[i] == !want[i]);
      if (want[i]) {
        std::string_view b;
        REQUIRE(sm2::datum_bytes(now[i].type, now[i].typmod, d[i], b) == 0);
        CHECK(b == *want[i]);
      }
    }
  }
}

TEST_CASE("a wide row decodes each attribute alone, across bitmap words") {
  // Verify off[] less the widths of earlier nulls finds every entry
  // when the null bitmap spans more than one 64-bit word.
  // 1. Build a 150-attribute schema of int4, text, int8 and bool in
  //    turn, and one tup_desc_t for it, reused for every call.
  // 2. Encode a row with nulls every third attribute and around
  //    the word edges, 63 to 65 and 127 to 129.
  // 3. Decode each attribute alone; each matches the full deform.
  // 4. A desc over a schema with a refused typmod fails every call
  //    with SM_ERR_INVALID.
  const sm2::type_t *types[] = {&sm2::type_int4, &sm2::type_text,
                                &sm2::type_int8, &sm2::type_bool};
  std::vector<sm2::attribute_t> schema;
  for (size_t i = 0; i < 150; i++) {
    schema.push_back(attr(*types[i % 4]));
  }
  sm2::tup_desc_t desc(schema);

  std::vector<std::optional<std::string>> row;
  for (size_t i = 0; i < schema.size(); i++) {
    bool null = i % 3 == 0 || (i >= 63 && i <= 65) || (i >= 127 && i <= 129);
    if (null) {
      row.push_back(std::nullopt);
    } else if (types[i % 4] == &sm2::type_int4) {
      row.push_back(le(static_cast<int32_t>(i)));
    } else if (types[i % 4] == &sm2::type_text) {
      row.push_back(vl("t" + std::to_string(i)));
    } else if (types[i % 4] == &sm2::type_int8) {
      row.push_back(le(static_cast<int64_t>(i) * 1000));
    } else {
      row.push_back(std::string(1, static_cast<char>(i % 2)));
    }
  }
  std::string t = encode(schema, row);
  REQUIRE(deform(schema, t) == row);

  for (size_t k = 0; k < schema.size(); k++) {
    CAPTURE(k);
    std::optional<std::string> d;
    REQUIRE(decode_bytes(desc, t, k, d) == 0);
    CHECK(d.has_value() == row[k].has_value());
    if (d && row[k]) {
      CHECK(*d == *row[k]);
    }
  }

  std::vector<sm2::attribute_t> refused = {attr(sm2::type_decimal64, 3)};
  sm2::tup_desc_t bad(refused);
  std::optional<std::string> d;
  CHECK(decode_bytes(bad, t, 0, d) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

TEST_CASE("tup_encode reuses its output string, and reads datums within it") {
  // Verify a reused output string, and datums deformed from the
  // string they are encoded into, give the bytes a fresh string does.
  // 1. Encode a row of an int4, a long text and a short text, with
  //    a long row and then a short row in one string.
  // 2. Each encode gives the bytes that encode into a fresh string.
  // 3. Deform the long row from that string, and encode the datums
  //    back into it: the bytes are the long row's, unchanged.
  // 4. Do the same with a 40-attribute row, past the attributes an
  //    encode holds on the stack.
  std::vector<sm2::attribute_t> schema = {
      attr(sm2::type_int4), attr(sm2::type_text), attr(sm2::type_text)};
  std::vector<std::optional<std::string>> long_row = {
      le(int32_t{7}), vl(std::string(300, 'x')), vl("short")};
  std::vector<std::optional<std::string>> short_row = {le(int32_t{8}),
                                                       std::nullopt, vl("y")};
  const std::string long_tuple = encode(schema, long_row);
  const std::string short_tuple = encode(schema, short_row);

  std::string t;
  values_t lv = datums_of(schema, long_row);
  REQUIRE(sm2::tup_encode(schema, lv.d(), lv.null(), t) == 0);
  CHECK(t == long_tuple);
  values_t sv = datums_of(schema, short_row);
  REQUIRE(sm2::tup_encode(schema, sv.d(), sv.null(), t) == 0);
  CHECK(t == short_tuple);

  // Datums that point into t, encoded back into t.
  auto reencode = [](const std::vector<sm2::attribute_t> &s,
                     const std::string &want) {
    std::string t = want;
    std::vector<sm2::datum_t> d(s.size());
    std::unique_ptr<bool[]> isnull(new bool[s.size()]);
    std::span<bool> nulls(isnull.get(), s.size());
    REQUIRE(sm2::tup_deform(s, t, d, nulls) == 0);
    REQUIRE(sm2::tup_encode(s, d, nulls, t) == 0);
    CHECK(t == want);
  };
  reencode(schema, long_tuple);

  std::vector<sm2::attribute_t> wide;
  std::vector<std::optional<std::string>> wide_row;
  for (size_t i = 0; i < 40; i++) {
    wide.push_back(attr(sm2::type_text));
    wide_row.push_back(
        vl(std::string(20 + i, static_cast<char>('a' + i % 26))));
  }
  reencode(wide, encode(wide, wide_row));
}
