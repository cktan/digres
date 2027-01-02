/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * Tests of the error state: ty_errnum(), ty_errmsg(), ty_errhint(),
 * ty_erridx(), ty_errname().
 */
#include <string.h>

#include <string>
#include <thread>

#include "doctest.h"
#include "error.h"
#include "ty.h"
#include "ty_bytea.h"
#include "ty_datetime.h"
#include "ty_datetime_text.h"
#include "ty_text.h"
#include "ty_tochar.h"
#include "ty_unicode.h"
#include "vl.h"

// Verify that the error state is per thread, and a message is kept.
// 1. Set an error on this thread.
// 2. Read it back here, and on a second thread read none.
TEST_CASE("the error state belongs to one thread") {
  // 1. Set an error on this thread.
  CHECK(-1 == ty_internal::set_error(TY_ERR_NOMEM, "out of memory"));
  // 2. Read it back here, and on a second thread read none.
  CHECK(TY_ERR_NOMEM == ty_errnum());
  CHECK(0 == strcmp("out of memory", ty_errmsg()));
  ty_errnum_t other = TY_ERR_LAST;
  std::thread t([&] { other = ty_errnum(); });
  t.join();
  CHECK(TY_OK == other);
}

// Verify that an error's row is kept, and belongs to one thread.
// 1. Set an error of row 7, and read the row here, and on a second thread
//    read 0.
// 2. Set an error of no row: the row is 0.
TEST_CASE("an error has a row") {
  // 1. Set an error of row 7, and read it on two threads.
  CHECK(-1 == ty_internal::set_error(TY_ERR_RANGE, "out of range", 7));
  CHECK(7 == ty_erridx());
  uint32_t other = 1;
  std::thread t([&] { other = ty_erridx(); });
  t.join();
  CHECK(0 == other);
  // 2. Set an error of no row.
  ty_err_range();
  CHECK(0 == ty_erridx());
}

// Verify that a message too long is cut, and the code has a name.
// 1. Set an error whose message is longer than the buffer.
// 2. Check the message is cut and ends in a NUL.
// 3. Check the names of two codes.
TEST_CASE("a long message is cut, and codes have names") {
  // 1. Set an error whose message is longer than the buffer.
  std::string big(1000, 'x');
  ty_internal::set_error(TY_ERR_INVALID, big.c_str());
  // 2. Check the message is cut and ends in a NUL.
  CHECK(strlen(ty_errmsg()) < big.size());
  CHECK(TY_ERR_INVALID == ty_errnum());
  // 3. Check the names of two codes.
  CHECK(0 == strcmp("TY_OK", ty_errname(TY_OK)));
  CHECK(0 == strcmp("TY_ERR_NOMEM", ty_errname(TY_ERR_NOMEM)));
}

// Verify that every code up to TY_ERR_LAST has its own name, which is the
// enumerator's.
// 1. Check the table below has an entry for each code, in order.
// 2. Check each code's name.
// 3. A number past the last code is "TY_ERR_UNKNOWN".
TEST_CASE("every error code has its name") {
#define TY_CODE(code) {code, #code}
  static const struct {
    ty_errnum_t code;
    const char *name;
  } codes[] = {
      TY_CODE(TY_OK),
      TY_CODE(TY_ERR_INVALID),
      TY_CODE(TY_ERR_NOMEM),
      TY_CODE(TY_ERR_EXCEPTION),
      TY_CODE(TY_ERR_RANGE),
      TY_CODE(TY_ERR_DIVZERO),
      TY_CODE(TY_ERR_UNDERFLOW),
      TY_CODE(TY_ERR_CORRUPT),
      TY_CODE(TY_ERR_LIMIT),
  };
#undef TY_CODE
  // 1. A new code must have an entry here.
  static_assert(sizeof(codes) / sizeof(codes[0]) == TY_ERR_LAST + 1);
  for (int i = 0; i <= TY_ERR_LAST; i++) {
    CHECK(i == codes[i].code);
    // 2. Check each code's name.
    CHECK(std::string(codes[i].name) == ty_errname(codes[i].code));
  }
  // 3. A number past the last code.
  CHECK(std::string("TY_ERR_UNKNOWN") ==
        ty_errname(static_cast<ty_errnum_t>(TY_ERR_LAST + 1)));
}

// Verify that an error's hint is kept, and a later error has none of it.
// 1. Set an error with a hint, and read it here, and on a second thread
//    read none.
// 2. Set an error with a hint too long: it is cut, and ends in a NUL.
// 3. Set an error with no hint, in each way: the hint is gone.
TEST_CASE("an error has a hint, and the next does not keep it") {
  // 1.
  CHECK(-1 == ty_internal::set_error_hint(TY_ERR_INVALID, "bad", "do this"));
  CHECK(TY_ERR_INVALID == ty_errnum());
  CHECK(std::string("bad") == ty_errmsg());
  CHECK(std::string("do this") == ty_errhint());
  CHECK(0 == ty_erridx());
  std::string other = "unread";
  std::thread t([&] { other = ty_errhint(); });
  t.join();
  CHECK(other.empty());
  // 2.
  std::string big(1000, 'x');
  ty_internal::set_error_hint(TY_ERR_INVALID, "bad", big.c_str());
  CHECK(127 == strlen(ty_errhint()));
  // 3.
  ty_internal::set_error(TY_ERR_RANGE, "out of range", 7);
  CHECK(std::string() == ty_errhint());
  CHECK(7 == ty_erridx());
  ty_internal::set_error_hint(TY_ERR_INVALID, "bad", "do this");
  ty_err_range();
  CHECK(std::string() == ty_errhint());
}

// Verify that each operation with a hint in PostgreSQL gives it.
// 1. Fail each operation, and check its hint.
// 2. Fail two of them in a way that has no hint: there is none.
TEST_CASE("the operations give PostgreSQL's hints") {
  const auto hint = [](int rc) {
    CHECK(-1 == rc);
    return std::string(ty_errhint());
  };
  ty_varlena_t *out = nullptr;
  int why, dterr;
  int32_t date;
  ty_dtin_extra_t extra;
  // 1.
  CHECK("Escape string must be empty or one character." ==
        hint(ty_text_like_escape(vl_t("a"), vl_t("ab"), true, &out)));
  CHECK("Unicode escapes must be \\XXXX, \\+XXXXXX, \\uXXXX, or "
        "\\UXXXXXXXX." == hint(ty_text_unistr(vl_t("\\zz"), &out, &why)));
  CHECK("Perhaps you need a different \"DateStyle\" setting." ==
        hint(ty_date_parse("13/13/2026", TY_DATEORDER_MDY, nullptr, &date,
                           &dterr, &extra)));
  ty_dch_format_t *f;
  ty_interval_t iv = {0, 1, 0};
  REQUIRE(0 == ty_dch_compile("Month", 5, false, &f));
  CHECK("Intervals are not tied to specific calendar dates." ==
        hint(ty_interval_to_char(&iv, f, nullptr, &out)));
  ty_free(f);
  CHECK("Input data is missing padding, is truncated, or is otherwise "
        "corrupted." ==
        hint(ty_bytea_decode(TY_BYTEA_ENC_BASE64, vl_t("YQ"), &out)));
  for (const char *fmt : {"%", "%x"}) {
    ty_format_t g;
    ty_format_spec_t spec;
    ty_format_begin(&g, fmt, strlen(fmt));
    CHECK("For a single \"%\" use \"%%\"." == hint(ty_format_next(&g, &spec)));
  }
  // 2.
  CHECK("" == hint(ty_text_unistr(vl_t("\\d800"), &out, &why)));
  CHECK("" == hint(ty_date_parse("nonsense", TY_DATEORDER_MDY, nullptr, &date,
                                 &dterr, &extra)));
}
