/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * Tests of the text of a float: as in the C locale, whatever the locale is.
 */
#include <errno.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <random>
#include <string>
#include <vector>

#include "doctest.h"
#include "fptext.h"
#include "ty_datetime.h"
#include "ty_decimal.h"
#include "ty_float.h"
#include "ty_interval.h"
#include "ty_tochar.h"
#include "vl.h"

namespace {

/* How reading s went: the value's bits, where it stopped, and errno. */
template <typename T, T (*READ)(const char *, char **)>
std::string outcome(const std::string &s) {
  char out[96];
  char *end;

  errno = 0;
  T v = READ(s.c_str(), &end);
  int e = errno;
  /* a number out of range has no value that a caller may use */
  bool none = ERANGE == e && (0 == v || isinf(v));
  snprintf(out, sizeof out, "%s%a end %d errno %d",
           none         ? "none "
           : isnan(v)   ? "nan "
           : signbit(v) ? "-"
                        : "+",
           none || isnan(v) ? 0.0 : fabs((double)v), (int)(end - s.c_str()), e);
  return out;
}

/* True if both readers do with s what strtod() and strtof() do. */
bool same_read(const std::string &s) {
  return outcome<double, strtod>(s) ==
             outcome<double, ty_internal::read_fp64>(s) &&
         outcome<float, strtof>(s) == outcome<float, ty_internal::read_fp32>(s);
}

/* The result of one call, or its error. */
std::string result(int rc, const std::string &ok) {
  return 0 == rc ? ok : "ERR " + std::string(ty_errmsg());
}

/* The to_char of v by fmt. */
std::string to_char(double v, const char *fmt) {
  ty_num_format_t *f;
  vl_out_t r;

  REQUIRE(0 == ty_num_compile(fmt, strlen(fmt), &f));
  int rc = ty_fp64_to_char(v, f, nullptr, &r);

  ty_free(f);
  return 0 == rc ? r.str() : "ERR " + std::string(ty_errmsg());
}

/* What each operation that reads or writes a float's text gives. */
std::vector<std::string> all_results() {
  std::vector<std::string> out;
  char buf[TY_FLOAT_TEXT_SIZE];
  double d = 0;
  float f = 0;
  ty_dec128_t dec = {};
  ty_interval_t iv = {};
  int64_t t = 0;
  int why = 0;
  int dterr = 0;
  int rc;

  rc = ty_fp64_parse("1.5", &d, nullptr, nullptr);
  out.push_back(result(rc, std::to_string((int)(d * 10))));
  rc = ty_fp32_parse("-2.25", &f, nullptr, nullptr);
  out.push_back(result(rc, std::to_string((int)(f * 100))));
  ty_fp64_format(1.5, 0, buf);
  out.push_back(buf);
  ty_fp32_format(1.5f, 0, buf);
  out.push_back(buf);

  rc = ty_dec128_from_double(2.5, 1, &dec);
  ty_dec128_format(&dec, buf);
  out.push_back(result(rc, buf));
  rc = ty_dec128_from_float(2.5, 15, &dec, &why);
  ty_dec128_format(&dec, buf);
  out.push_back(result(rc, buf));
  /* too many digits for a division of two doubles: read as a text */
  dec.value = (ty_int128_t)1234567890123456789 * 1000;
  dec.scale = 20;
  out.push_back(std::to_string((int)(ty_dec128_to_double(&dec) * 1000)));
  out.push_back(std::to_string((int)(ty_dec128_to_fp64(&dec) * 1000)));
  out.push_back(std::to_string((int)(ty_dec128_to_fp32(&dec) * 1000)));

  for (const char *s : {"1.5 seconds", "PT1.5S", "1.5 days"}) {
    rc = ty_interval_parse(s, TY_INTERVAL_FULL_RANGE, TY_INTSTYLE_POSTGRES, &iv,
                           &dterr);
    out.push_back(result(rc, std::to_string(iv.day) + " days " +
                                 std::to_string(iv.time)));
  }
  out.push_back(to_char(1234.5, "9999.99"));
  out.push_back(to_char(1234.5, "9.99EEEE"));
  out.push_back(result(ty_time_make(25, 0, 1.5, &t), ""));
  out.push_back(result(ty_time_make(25, 0, 5, &t), ""));
  out.push_back(result(ty_timestamptz_from_epoch(1.5e20, &t), ""));
  return out;
}

} // namespace

// Verify that the readers do what strtod() and strtof() do in the C locale:
// the value to the bit, where the number stops, and errno.
// 1. Signs, points, exponents cut short, hexadecimal, and names.
// 2. The limits: overflow, underflow, subnormals, and ties.
// 3. Random numbers of 1 to 40 digits with any exponent.
// 4. Random texts of the bytes a number may have.
TEST_CASE("the text of a float reads as strtod reads it") {
  // 1. Signs, points, exponents cut short, hexadecimal, and names.
  for (const char *s :
       {"",       "+",     "-",         ".",         "+.",        "1",
        "+1.5",   "-1.5",  "+-1",       "-+1",       "--1",       "++1",
        ".5",     "5.",    "-.5e1",     "1e",        "1e+",       "1e5",
        "1E-5",   "1e5.5", "1.5.5",     "1,5",       "1.5,2.5",   "1-2",
        "00012",  "-0",    "0",         "0x",        "0x1",       "0X1F",
        "0x.8",   "0x.",   "0x.p1",     "0x1p",      "0x1p3",     "0x1.8p-3z",
        "-0x1p3", "0x-1",  "0x+1",      "0xinf",     "0xnan",     "0xg",
        "inf",    "+inf",  "-Infinity", "INFINIT",   "infinityx", "nan",
        "-nan",   "+NaN",  "nan(12)",   "nan(a_1)z", "nan(",      "nan(-)",
        "e5",     "x1",    "1_000",     "0x1p99999", "0x1p-99999"}) {
    CAPTURE(s);
    CHECK(same_read(s));
  }

  // 2. The limits: overflow, underflow, subnormals, and ties.
  for (const char *s : {"1.7976931348623157e308",
                        "1.7976931348623159e308",
                        "1e309",
                        "-1e309",
                        "3.4028235e38",
                        "3.4028236e38",
                        "1e39",
                        "1e-400",
                        "-1e-400",
                        "4.9e-324",
                        "2.4e-324",
                        "2.5e-324",
                        "1e-310",
                        "2.2250738585072014e-308",
                        "1e-45",
                        "7e-46",
                        "1e-40",
                        "9007199254740993",
                        "9007199254740992.99999999999999999999999999",
                        "16777217",
                        "1e99999999999999999999",
                        "1e-99999999999999999999",
                        "0e99999999999999999999"}) {
    CAPTURE(s);
    CHECK(same_read(s));
  }

  std::mt19937_64 rng(99);
  int bad = 0;

  // 3. Random numbers of 1 to 40 digits with any exponent.
  for (int i = 0; i < 200000; i++) {
    int n = 1 + (int)(rng() % 40);
    int point = (int)(rng() % 41);
    int spread = 0 == i % 2 ? 45 : 340;
    std::string s = 0 == rng() % 2 ? "-" : "";

    for (int k = 0; k < n; k++) {
      if (k == point) {
        s += '.';
      }
      s += (char)('0' + rng() % 10);
    }
    if (0 != rng() % 3) {
      s += "e" + std::to_string((int)(rng() % (2 * spread)) - spread);
    }
    if (!same_read(s) && bad++ < 5) {
      FAIL_CHECK(s);
    }
  }

  // 4. Random texts of the bytes a number may have.
  static const char k_bytes[] = "00112599..eE+-xXpPabfFinINty(), _";

  for (int i = 0; i < 200000; i++) {
    std::string s;

    do {
      s += k_bytes[rng() % (sizeof k_bytes - 1)];
    } while (0 != rng() % 8);
    if (' ' != s[0] && !same_read(s) && bad++ < 5) {
      FAIL_CHECK(s);
    }
  }
  CHECK(0 == bad);
}

// Verify that the writer does what printf() does in the C locale.
// 1. Write values of any exponent by %e, %f and %g, at 0 to 40 places.
// 2. A buffer too small gives an empty text.
TEST_CASE("the text of a float is written as printf writes it") {
  static const struct {
    const char *printf_fmt;
    std::chars_format fmt;
  } k_fmts[] = {{"%.*e", std::chars_format::scientific},
                {"%.*f", std::chars_format::fixed},
                {"%.*g", std::chars_format::general}};
  std::mt19937_64 rng(99);
  char want[512];
  char got[512];
  int bad = 0;

  // 1. Write values of any exponent by %e, %f and %g, at 0 to 40 places.
  for (int i = 0; i < 100000; i++) {
    double v;
    uint64_t bits = rng();

    switch (i % 3) {
    case 0:
      memcpy(&v, &bits, sizeof v);
      break;
    case 1: /* ties */
      v = (double)(int64_t)(bits % 200001) / 8 - 12500;
      break;
    default:
      v = ldexp((double)bits, -(int)(rng() % 90));
    }
    if (!isfinite(v)) {
      continue;
    }
    for (const auto &f : k_fmts) {
      int prec = (int)(rng() % 41);
      int n = snprintf(want, sizeof want, f.printf_fmt, prec, v);
      size_t len = ty_internal::write_fp64(got, sizeof got, v, f.fmt, prec);

      if (((size_t)n != len || 0 != strcmp(want, got)) && bad++ < 5) {
        FAIL_CHECK(std::string(want) << " is written " << got);
      }
    }
  }
  CHECK(0 == bad);

  // 2. A buffer too small gives an empty text.
  CHECK(0 ==
        ty_internal::write_fp64(got, 4, 1234, std::chars_format::fixed, 0));
  CHECK(std::string() == got);
  CHECK(3 == ty_internal::write_fp64(got, 4, 123, std::chars_format::fixed, 0));
}

// Verify that a locale with a decimal comma changes no result of ty.
// 1. Take the results in the C locale, and check a few.
// 2. Give this thread a German LC_NUMERIC; skip if the machine has none.
// 3. Check that it has a comma, and that the results are the same.
TEST_CASE("a locale with a decimal comma changes no result") {
  // 1. Take the results in the C locale, and check a few.
  std::vector<std::string> want = all_results();

  CHECK("15" == want[0]);
  CHECK("1.5" == want[2]);
  CHECK("2.5" == want[4]);

  // 2. Give this thread a German LC_NUMERIC; skip if the machine has none.
  locale_t de = newlocale(LC_NUMERIC_MASK, "de_DE.UTF-8", (locale_t)0);

  if ((locale_t)0 == de) {
    MESSAGE("skipped: this machine has no locale de_DE.UTF-8");
    return;
  }
  locale_t before = uselocale(de);

  // 3. Check that it has a comma, and that the results are the same.
  char probe[16];

  snprintf(probe, sizeof probe, "%.1f", 1.5);
  std::vector<std::string> got = all_results();

  uselocale(before);
  freelocale(de);
  CHECK(std::string("1,5") == probe);
  CHECK(want == got);
  for (size_t i = 0; i < want.size(); i++) {
    CAPTURE(i);
    CHECK(want[i] == got[i]);
  }
}
