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
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <random>
#include <string>
#include <thread>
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
  uint64_t bits = 0;

  errno = 0;
  T v = READ(s.c_str(), &end);
  int e = errno;
  memcpy(&bits, &v, sizeof v);
  snprintf(out, sizeof out, "%016llx end %d errno %d", (unsigned long long)bits,
           (int)(end - s.c_str()), e);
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
  /* two that strtod_l() reads: a hexadecimal number, and a subnormal */
  rc = ty_fp64_parse("0x1.8p3", &d, nullptr, nullptr);
  out.push_back(result(rc, std::to_string((int)d)));
  rc = ty_fp64_parse("1.5e-310", &d, nullptr, nullptr);
  out.push_back(result(rc, std::to_string((int)(d * 1e300 * 1e11))));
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
    CAPTURE(std::string(s));
    CHECK(same_read(s));
  }
  // A NaN keeps the payload in its text.
  for (const char *s : {"-nan(0x42)", "+nan(12)", "nan()", "nan(0)", "nan(077)",
                        "nan(0xg)", "nan(4194303)", "nan(4194304)",
                        "nan(0x7ffffffffffff)", "nan(0xffffffffffffffff)"}) {
    CAPTURE(std::string(s));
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
                        "2.2250738585072013e-308",
                        "2.2250738585072012e-308",
                        "-2.2250738585072012e-308",
                        "2.2250738585072011e-308",
                        "2.2250738585072009e-308",
                        "0x1p-1022",
                        "0x1p-1023",
                        "0x1p-1074",
                        "0x1p-1075",
                        "0x1.8p-1075",
                        "0x1.fffffffffffffp-1023",
                        "0x1.fffffffffffff8p-1023",
                        "0x1p1023",
                        "0x1p1024",
                        "1.17549435e-38",
                        "1.1754943e-38",
                        "1.17549434e-38",
                        "0x1p-126",
                        "0x1p-127",
                        "0x1p-149",
                        "0x1p-150",
                        "0x1.ffffffp-127",
                        "1e-45",
                        "7e-46",
                        "1e-40",
                        "9007199254740993",
                        "9007199254740992.99999999999999999999999999",
                        "16777217",
                        "1e99999999999999999999",
                        "1e-99999999999999999999",
                        "0e99999999999999999999"}) {
    CAPTURE(std::string(s));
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

// Verify that the callers see the same: a parsed float keeps its NaN's
// payload, and an interval takes a tiny number only if strtod() does.
// 1. Parse two NaNs with a payload, and check their bits.
// 2. Parse an interval of a subnormal that is exact: no error.
// 3. Parse one of a number that is rounded to the smallest normal: refused.
TEST_CASE("a NaN's payload, and the tiny numbers of an interval") {
  // 1. Parse two NaNs with a payload, and check their bits.
  double d = 0;
  float f = 0;
  uint64_t bits;
  uint32_t bits32;

  REQUIRE(0 == ty_fp64_parse("nan(12)", &d, nullptr, nullptr));
  memcpy(&bits, &d, sizeof bits);
  CHECK(0x7ff800000000000cULL == bits);
  REQUIRE(0 == ty_fp32_parse("-nan(0x42)", &f, nullptr, nullptr));
  memcpy(&bits32, &f, sizeof bits32);
  CHECK(0xffc00042U == bits32);

  // 2. Parse an interval of a subnormal that is exact: no error.
  ty_interval_t iv = {};
  int dterr = 0;

  CHECK(0 == ty_interval_parse("PT0x1p-1023S", TY_INTERVAL_FULL_RANGE,
                               TY_INTSTYLE_POSTGRES, &iv, &dterr));
  CHECK(0 == iv.time);

  // 3. Parse one of a number that is rounded to the smallest normal: refused.
  CHECK(0 != ty_interval_parse("PT2.2250738585072012e-308S",
                               TY_INTERVAL_FULL_RANGE, TY_INTSTYLE_POSTGRES,
                               &iv, &dterr));
}

// Verify that a NaN whose payload is too large is read alike with any sign.
// This fails without the fix of issue 1.108 on a glibc before 2.41 only,
// which sets ERANGE for such a payload; so strtod() is not asked here.
// 1. Read each form by the two readers: no errno, and all the text read.
// 2. Parse it by the two public parsers, without an end pointer and with
//    one: a NaN with every bit of the payload set, and all the text read.
// 3. Parse it with a text after it: the end is after the parenthesis.
TEST_CASE("a NaN's payload that is too large is read alike with any sign") {
  for (const char *sign : {"", "+", "-"}) {
    std::string s = std::string(sign) + "nan(99999999999999999999999)";
    uint64_t want = '-' == *sign ? ~0ULL : ~0ULL >> 1;
    uint32_t want32 = '-' == *sign ? ~0U : ~0U >> 1;
    char *stop;

    CAPTURE(s);
    // 1. Read each form by the two readers.
    errno = 0;
    ty_internal::read_fp64(s.c_str(), &stop);
    CHECK(0 == errno);
    CHECK('\0' == *stop);
    ty_internal::read_fp32(s.c_str(), &stop);
    CHECK(0 == errno);
    CHECK('\0' == *stop);

    // 2. Parse it by the two public parsers, 3. and with a text after it.
    for (const char *after : {"", ",1)"}) {
      std::string text = s + after;
      const char *end = nullptr;
      const char **endp = '\0' == *after ? nullptr : &end;

      for (int i = 0; i < 2; i++, endp = &end) {
        double d = 0;
        float f = 0;
        uint64_t bits;
        uint32_t bits32;
        size_t len = 0;

        REQUIRE(0 == ty_fp64_parse(text.c_str(), &d, endp, &len));
        memcpy(&bits, &d, sizeof bits);
        CHECK(want == bits);
        CHECK(s.size() == len);
        CHECK((nullptr == endp || text.c_str() + s.size() == end));
        REQUIRE(0 == ty_fp32_parse(text.c_str(), &f, endp, &len));
        memcpy(&bits32, &f, sizeof bits32);
        CHECK(want32 == bits32);
        CHECK(s.size() == len);
        CHECK((nullptr == endp || text.c_str() + s.size() == end));
      }
    }
  }
}

namespace {

/* Set in a process that reads floats before main(). */
const char k_early_env[] = "TY_TEST_READ_BEFORE_MAIN";

/* Floats read in a global initializer, if k_early_env is set. */
struct early_read_t {
  bool ran = false;
  int rc64 = -1;
  int rc32 = -1;
  double d = 0;
  float f = 0;

  /* Read the two hexadecimal numbers, which need the C locale. */
  early_read_t() {
    if (getenv(k_early_env)) {
      ran = true;
      rc64 = ty_fp64_parse("0x1.8p0", &d, nullptr, nullptr);
      rc32 = ty_fp32_parse("-0x1.4p1", &f, nullptr, nullptr);
    }
  }
};

/* The priority runs it before every initializer of ty, in any link order. */
early_read_t g_early __attribute__((init_priority(101)));

/* Run the skipped test case that name matches in a new process of this
   program, with env set before it: its exit status. */
int run_child(const std::string &env, const std::string &name) {
  char self[4096];
  ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);

  REQUIRE(0 < n);
  self[n] = '\0';
  return system((env + " '" + self + "' --no-skip --test-case='" + name +
                 "' > /dev/null 2>&1")
                    .c_str());
}

} // namespace

// The child of the next test. It is skipped unless that test runs it.
// 1. Check the values that a global initializer read.
TEST_CASE("child: floats read before main" * doctest::skip()) {
  REQUIRE(g_early.ran);
  CHECK(0 == g_early.rc64);
  CHECK(0 == g_early.rc32);
  CHECK(1.5 == g_early.d);
  CHECK(-2.5f == g_early.f);
}

// Verify that a global initializer can read a float before ty's own
// initializers have run (ISSUE.md 1.115).
// 1. Run the test above in a process of its own, as a fault ends it.
// 2. Check that it passed.
TEST_CASE("a global initializer reads a float") {
  CHECK(0 == run_child(std::string(k_early_env) + "=1", "child: floats read*"));
}

// The child of the next test: 16 threads read the first float of a process
// at once, and none is refused. It is skipped unless that test runs it.
// The number is hexadecimal, as from_chars() reads a decimal, and no
// decimal of common size needs the C locale.
// 1. Start the threads, which wait for a flag.
// 2. Set the flag, and count the reads that fail.
TEST_CASE("child: the first float of a process, by threads" * doctest::skip()) {
  std::atomic<bool> go{false};
  std::atomic<int> bad{0};
  std::vector<std::thread> threads;

  // 1. Start the threads, which wait for a flag.
  for (int i = 0; i < 16; i++) {
    threads.emplace_back([&] {
      double d = 0;

      while (!go) {
      }
      if (0 != ty_fp64_parse("0x1p9", &d, nullptr, nullptr) || 512 != d) {
        bad++;
      }
    });
  }
  // 2. Set the flag, and count the reads that fail.
  go = true;
  for (std::thread &t : threads) {
    t.join();
  }
  CHECK(0 == bad);
}

// Verify that threads can read the first float of a process at once: what
// the reader makes on its first use must not leave errno set (ISSUE.md 1.109).
// 1. Run the test above in 300 processes, as each has one first read. About
//    1 in 27 failed when the C locale was made at the first read.
// 2. Check that each passed.
TEST_CASE("threads read the first float of a process at once") {
  int failed = 0;

  for (int i = 0; i < 300; i++) {
    failed += 0 != run_child("", "child: the first float*");
  }
  CHECK(0 == failed);
}

// Verify that a number is read without looking at the rest of the text, so
// an interval of many fields takes time linear in them.
// 1. Parse an interval of 200,000 fields.
// 2. Check its value, and that it took less than 2 s of processor time. It
//    takes milliseconds; a scan of the rest for each field takes 30 s.
TEST_CASE("an interval of many fields is read in linear time") {
  // 1. Parse an interval of 200,000 fields.
  std::string s = "P";
  ty_interval_t iv = {};
  int dterr = 0;

  for (int i = 0; i < 200000; i++) {
    s += "1D";
  }
  clock_t start = clock();
  int rc = ty_interval_parse(s.c_str(), TY_INTERVAL_FULL_RANGE,
                             TY_INTSTYLE_POSTGRES, &iv, &dterr);
  clock_t took = clock() - start;

  // 2. Check its value, and that it took less than 2 s of processor time.
  CHECK(0 == rc);
  CHECK(200000 == iv.day);
  CHECK(took < 2 * CLOCKS_PER_SEC);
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
  CHECK("12" == want[2]);
  CHECK("15" == want[3]);
  CHECK("1.5" == want[4]);
  CHECK("2.5" == want[6]);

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
