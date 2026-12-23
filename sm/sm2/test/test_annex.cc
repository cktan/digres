/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_annex.cc -- the annex of a column store table's RG version
 * (src/col/annex.cc, ../../COLANNEX_PLAN.md): the annex pointer, the
 * tuple codec's handling of it, and the annex's records.
 */

#include "db.h"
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

namespace {

/*
 * An annex in memory, of files of file_bytes: a writer that appends to
 * its files, and a reader of them.
 */
struct mem_annex_t {
  std::vector<std::string> files;
  uint64_t file_bytes;

  /* A writer of (storeid 9, rg_id 7, ver 1) over the files. */
  sm2::annex_writer_t writer() {
    sm2::annex_writer_t w;
    w.storeid = 9;
    w.rg_id = 7;
    w.ver = 1;
    w.file_bytes = file_bytes;
    w.append = [this](uint32_t n, std::string_view bytes) {
      // A file is made at its first byte, and each but the last is full.
      if (files.size() <= n) {
        files.resize(n + 1);
      }
      files[n] += bytes;
      REQUIRE(files[n].size() <= sm2::annex_header_len + file_bytes);
      return 0;
    };
    return w;
  }

  /* Read p's value back, into out: 0 or -1. */
  int read(const std::string &ptr, std::string &out) {
    sm2::annex_ptr_t p{};
    REQUIRE(sm2::parse_annex_ptr(ptr, p));
    return sm2::annex_read(
        p,
        [this](uint32_t n, uint64_t offset, uint64_t length,
               std::string &bytes) {
          if (n >= files.size() || offset + length > files[n].size()) {
            return sm1::seterr(sm1::SM_ERR_CORRUPT, "short file");
          }
          bytes = files[n].substr(offset, length);
          return 0;
        },
        out, file_bytes);
  }
};

/* A value of n bytes that no other n gives. */
std::string value_of(size_t n) {
  std::string v(n, 'x');
  for (size_t i = 0; i < n; i += 97) {
    v[i] = static_cast<char>('a' + (i / 97) % 26);
  }
  return v;
}

} // namespace

// Verify records go end to end, cross into the next file where one is
// full, and read back, with files of 2^20 bytes.
// 1. A value of 1,000 bytes: its record is at address 0, 1,004 bytes
//    of file 0 past its header; its pointer names it.
// 2. A value of 2^20 bytes: its record, at 1,004, fills file 0 and
//    goes on into file 1.
// 3. A value of 2 * 2^20 bytes crosses two boundaries, into file 3.
// 4. Each value reads back whole.
TEST_CASE("annex records go end to end, across files, and read back") {
  const uint64_t fb = uint64_t{1} << 20;
  const uint64_t hl = sm2::annex_header_len;
  mem_annex_t m{{}, fb};
  sm2::annex_writer_t w = m.writer();
  std::string a = value_of(1000), b = value_of(fb), c = value_of(2 * fb);
  std::string pa, pb, pc;
  // 1. In one file.
  REQUIRE(sm2::annex_add(w, a, pa) == 0);
  sm2::annex_ptr_t p{};
  REQUIRE(sm2::parse_annex_ptr(pa, p));
  CHECK(p.size == 1000);
  CHECK(p.storeid == 9);
  CHECK(p.rg_id == 7);
  CHECK(p.ver == 1);
  CHECK(p.address == 0);
  REQUIRE(m.files.size() == 1);
  CHECK(m.files[0].size() == hl + 1004);
  // 2. Across one boundary.
  REQUIRE(sm2::annex_add(w, b, pb) == 0);
  REQUIRE(sm2::parse_annex_ptr(pb, p));
  CHECK(p.address == 1004);
  REQUIRE(m.files.size() == 2);
  CHECK(m.files[0].size() == hl + fb);
  CHECK(m.files[1].size() == hl + 1004 + fb + 4 - fb);
  // 3. Across two.
  REQUIRE(sm2::annex_add(w, c, pc) == 0);
  CHECK(m.files.size() == 4);
  CHECK(w.size == 1004 + (fb + 4) + (2 * fb + 4));
  // 4. Back.
  std::string out;
  REQUIRE_MESSAGE(m.read(pa, out) == 0, sm1::errmsg());
  CHECK(out == a);
  REQUIRE_MESSAGE(m.read(pb, out) == 0, sm1::errmsg());
  CHECK(out == b);
  REQUIRE_MESSAGE(m.read(pc, out) == 0, sm1::errmsg());
  CHECK(out == c);
}

// Verify a record that ends exactly at a file's end leaves the next
// record at the start of the next file, and an empty value is a record
// too.
// 1. A value of 2^20 - 4 bytes: its record fills file 0, and no file 1
//    is made.
// 2. A value of 10 bytes: its record is at address 2^20, file 1's
//    offset 0.
// 3. An empty value: a record of its CRC32C alone; each reads back.
TEST_CASE("an annex record that ends at a file's end") {
  const uint64_t fb = uint64_t{1} << 20;
  const uint64_t hl = sm2::annex_header_len;
  mem_annex_t m{{}, fb};
  sm2::annex_writer_t w = m.writer();
  std::string a = value_of(fb - 4), b = value_of(10);
  std::string pa, pb, pe;
  // 1. A full file.
  REQUIRE(sm2::annex_add(w, a, pa) == 0);
  REQUIRE(m.files.size() == 1);
  CHECK(m.files[0].size() == hl + fb);
  // 2. The next file.
  REQUIRE(sm2::annex_add(w, b, pb) == 0);
  sm2::annex_ptr_t p{};
  REQUIRE(sm2::parse_annex_ptr(pb, p));
  CHECK(p.address == fb);
  REQUIRE(m.files.size() == 2);
  CHECK(m.files[1].size() == hl + 14);
  // 3. Empty, and each back.
  REQUIRE(sm2::annex_add(w, "", pe) == 0);
  std::string out;
  REQUIRE(m.read(pa, out) == 0);
  CHECK(out == a);
  REQUIRE(m.read(pb, out) == 0);
  CHECK(out == b);
  REQUIRE(m.read(pe, out) == 0);
  CHECK(out.empty());
}

// Verify a record whose bytes changed, or that its file is too short
// for, is corruption, and a value past 1 GB is refused.
// 1. Change one byte of a value in its file: the read fails with
//    SM_ERR_CORRUPT.
// 2. Cut the file short of a record: SM_ERR_CORRUPT.
// 3. A pointer whose size is wrong reads bytes that fail the CRC32C.
// 4. A value of 1 GB + 1 bytes is refused with SM_ERR_INVALID; this
//    test passes a view, and allocates none of it.
TEST_CASE("an annex record changed or cut short is corruption") {
  const uint64_t fb = uint64_t{1} << 20;
  mem_annex_t m{{}, fb};
  sm2::annex_writer_t w = m.writer();
  std::string a = value_of(3000), b = value_of(500);
  std::string pa, pb, out;
  REQUIRE(sm2::annex_add(w, a, pa) == 0);
  REQUIRE(sm2::annex_add(w, b, pb) == 0);
  // 1. A changed byte.
  m.files[0][100] ^= 0x01;
  CHECK(m.read(pa, out) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  m.files[0][100] ^= 0x01;
  REQUIRE(m.read(pa, out) == 0);
  // 2. Cut short.
  m.files[0].resize(sm2::annex_header_len + 3004 + 200);
  CHECK(m.read(pb, out) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  // 3. A wrong size.
  sm2::annex_ptr_t p{};
  REQUIRE(sm2::parse_annex_ptr(pa, p));
  p.size = 2999;
  CHECK(m.read(sm2::make_annex_ptr(p), out) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  // 4. Too long.
  std::string_view huge(a.data(), sm2::annex_max_value + 1);
  std::string ph;
  CHECK(sm2::annex_add(w, huge, ph) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_INVALID);
}

// Verify a pointer that no annex_add makes is corruption, found before
// any memory is reserved or any file read (ISSUE.md 1.12), with files of
// 2^20 bytes.
// 1. Write a value: its pointer reads back, with the files read.
// 2. Change its pointer, one field at a time: a size past 1 GB, the
//    largest size, a version past sm1's last, an address whose record
//    ends past the last address, and one in a file past the last file
//    number. Each read fails with SM_ERR_CORRUPT, and reads no file.
TEST_CASE("an annex pointer no annex makes is corruption") {
  const uint64_t fb = uint64_t{1} << 20;
  mem_annex_t m{{}, fb};
  sm2::annex_writer_t w = m.writer();
  std::string a = value_of(3000), pa, out;
  REQUIRE(sm2::annex_add(w, a, pa) == 0);
  sm2::annex_ptr_t good{};
  REQUIRE(sm2::parse_annex_ptr(pa, good));
  int reads = 0;
  auto read = [&](const sm2::annex_ptr_t &p) {
    return sm2::annex_read(
        p,
        [&](uint32_t n, uint64_t offset, uint64_t length, std::string &bytes) {
          reads++;
          if (n >= m.files.size() || offset + length > m.files[n].size()) {
            return sm1::seterr(sm1::SM_ERR_CORRUPT, "short file");
          }
          bytes = m.files[n].substr(offset, length);
          return 0;
        },
        out, fb);
  };
  // 1. The pointer as written.
  REQUIRE(read(good) == 0);
  CHECK(out == a);
  CHECK(reads > 0);
  // 2. Each field wrong.
  std::vector<sm2::annex_ptr_t> bad(5, good);
  bad[0].size = static_cast<uint32_t>(sm2::annex_max_value + 1);
  bad[1].size = UINT32_MAX;
  bad[2].ver = sm1::fileset_last_ver + 1;
  bad[3].address = UINT64_MAX - 100;
  bad[4].address = fb * (uint64_t{UINT32_MAX} + 1);
  for (size_t i = 0; i < bad.size(); i++) {
    CAPTURE(i);
    reads = 0;
    CHECK(read(bad[i]) == -1);
    CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
    CHECK(reads == 0);
  }
}

// Verify an annex file whose magic is not this build's is refused: one
// made by the other build, debug or release, or with no magic at all.
// 1. Write a value; it reads back.
// 2. Put the other build's magic in its file's header: the read fails
//    with SM_ERR_CORRUPT, and says which build made it.
// 3. Put a magic of neither build: SM_ERR_CORRUPT, "bad magic".
TEST_CASE("an annex file of the other build is refused") {
  mem_annex_t m{{}, uint64_t{1} << 20};
  sm2::annex_writer_t w = m.writer();
  std::string a = value_of(3000), pa, out;
  // 1. Written.
  REQUIRE(sm2::annex_add(w, a, pa) == 0);
  REQUIRE(m.read(pa, out) == 0);
  // 2. The other build's.
#ifdef NDEBUG
  m.files[0].replace(0, 4, "SAXD");
  const char *made = "annex: file made by a debug build";
#else
  m.files[0].replace(0, 4, "SAX1");
  const char *made = "annex: file made by a release build";
#endif
  CHECK(m.read(pa, out) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  CHECK(std::string(sm1::errmsg()) == made);
  // 3. Neither.
  m.files[0].replace(0, 4, "XXXX");
  CHECK(m.read(pa, out) == -1);
  CHECK(sm1::errnum() == sm1::SM_ERR_CORRUPT);
  CHECK(std::string(sm1::errmsg()) == "annex: bad magic");
}

// Verify an annex written through sm1's file set reads back through it,
// in the writing transaction and after its commit.
// 1. Write two values to the annex of (1, 0) through annex_writer.
// 2. Read each back in the transaction, before the put.
// 3. Put the set's key; commit; a new transaction reads each back.
TEST_CASE("an annex is written and read through sm1's file set") {
  db_t db;
  sm1::session_t *s = db.open();
  std::string a = value_of(5000), b = value_of(70000);
  std::string pa, pb, out;
  // 1. Written.
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  sm2::annex_writer_t w = sm2::annex_writer(s, db.store(), 1, 0);
  REQUIRE_MESSAGE(sm2::annex_add(w, a, pa) == 0, sm1::errmsg());
  REQUIRE_MESSAGE(sm2::annex_add(w, b, pb) == 0, sm1::errmsg());
  // 2. Read in the transaction.
  sm2::annex_ptr_t p{};
  REQUIRE(sm2::parse_annex_ptr(pb, p));
  REQUIRE_MESSAGE(sm2::annex_fetch(s, p, out) == 0, sm1::errmsg());
  CHECK(out == b);
  // 3. Committed.
  REQUIRE(sm1::fileset_put(s, db.store(), 1, 0, "rg") == 0);
  REQUIRE(sm1::commit(s) == 0);
  REQUIRE(sm1::begin(s, sm1::xctlevel_t::read_committed) == 0);
  REQUIRE(sm2::parse_annex_ptr(pa, p));
  REQUIRE_MESSAGE(sm2::annex_fetch(s, p, out) == 0, sm1::errmsg());
  CHECK(out == a);
  REQUIRE(sm2::parse_annex_ptr(pb, p));
  REQUIRE(sm2::annex_fetch(s, p, out) == 0);
  CHECK(out == b);
  REQUIRE(sm1::commit(s) == 0);
}
