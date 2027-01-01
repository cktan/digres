/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_eval_run.cc -- the machine of the evaluation engine (ty_eval.h): a
 * program run on vectors and scalars, its results as tyvec_print writes
 * them, and its errors, which only rows that need them raise.
 */
#include "doctest.h"
#include "ty_eval.h"
#include "ty_print.h"
#include "ty_vec.h"

#include <string.h>

#include <limits>
#include <string>
#include <type_traits>
#include <vector>

namespace {

/* A compiled program and its run, for batches of up to 64 rows. */
struct prog_run_t {
  ty_prog_t *prog = nullptr;
  ty_run_t *run = nullptr;
  explicit prog_run_t(const std::string &text) {
    REQUIRE_MESSAGE(0 == ty_prog_compile(text.data(), text.size(), &prog),
                    ty_errmsg());
    REQUIRE(0 == ty_run_new(prog, 64, &run));
  }
  ~prog_run_t() {
    ty_run_free(run);
    ty_prog_free(prog);
  }
};

/*
 * Run p on n rows of args, and give its result as text: tyvec_print's lines
 * for a vector of T, or "scalar " and ty_print's text, "null", or "ERR" with
 * the error's name, row and message.
 */
template <typename T>
std::string run(prog_run_t &p, uint32_t n, const std::vector<ty_arg_t> &args,
                bool vec = true) {
  ty_result_t r;
  if (0 != ty_run(p.run, n, args.data(), &r)) {
    return std::string("ERR ") + ty_errname(ty_errnum()) + " row " +
           std::to_string(ty_erridx()) + ": " + ty_errmsg();
  }
  std::string s;
  if (vec) {
    tyvec_print(n, r.flags, static_cast<const T *>(r.values), s, {});
  } else if (r.flags[0] & TY_VEC_NULL) {
    s = "scalar null";
  } else {
    s = "scalar ";
    T v;
    memcpy(&v, r.values, sizeof v);
    if constexpr (std::is_same_v<T, uint8_t>) {
      ty_print(0 != v, s);
    } else {
      ty_print(v, s);
    }
  }
  return s;
}

} // namespace

// Verify EVAL_PLAN.md §1's example on a batch: a scalar computed once,
// splat, vector compares, and SQL's AND of nulls.
// 1. Six rows of x and y, with nulls in each, and lim a scalar.
// 2. x > lim + 1 AND y < 10, row by row: false AND null is false.
// 3. With a null lim, every row null but those whose y settles it.
TEST_CASE("a run gives the plan's example row by row") {
  prog_run_t p("(fn [x:i32.v y:i32.v lim:i32]\n"
               "  (and.bool.vv (cmp.gt.i32.vv x (splat.i32 (add.i32 lim 1)))\n"
               "              (cmp.lt.i32.vv y (splat.i32 10))))");
  // 1. The rows.
  const int32_t x[] = {9, 2, 9, 0, 9, 2}, y[] = {1, 1, 20, 0, 0, 0};
  const uint8_t fx[] = {0, 0, 0, TY_VEC_NULL, 0, 0};
  const uint8_t fy[] = {0, 0, 0, 0, TY_VEC_NULL, TY_VEC_NULL};
  int32_t lim = 5;
  // 2. Row by row.
  CHECK(run<uint8_t>(p, 6, {{x, fx}, {y, fy}, {&lim, nullptr}}) ==
        "0 t\n1 f\n2 f\n3 null\n4 null\n5 f\n");
  // 3. A null lim.
  const uint8_t null = TY_VEC_NULL;
  CHECK(run<uint8_t>(p, 6, {{x, fx}, {y, fy}, {&lim, &null}}) ==
        "0 null\n1 null\n2 f\n3 null\n4 null\n5 null\n");
}

// Verify that a row's error is raised only where its row needs it, as
// EVAL_PLAN.md §7 says.
// 1. (b = 0) OR (100 / b > 1): the division fails where b is 0, and the OR,
//    whose left side is true there, drops it.
// 2. (100 / b > 1) AND (b = 0): the left side's error is raised, at the
//    lowest row it fails in.
// 3. A vector if whose other arm divides by 0 there: no error.
// 4. A row not valid, whose division fails: never raised.
// 5. Every row fails: the lowest valid one is raised.
TEST_CASE("a run raises a row's error only where the row needs it") {
  const int32_t b[] = {4, 0, 200, 0, 1};
  // 1. OR drops it.
  prog_run_t p1("(fn [b:i32.v] (or.bool.vv (cmp.eq.i32.vv b (splat.i32 0))\n"
                "  (cmp.gt.i32.vv (div.i32.vv (splat.i32 100) b) (splat.i32 "
                "1))))");
  CHECK(run<uint8_t>(p1, 5, {{b, nullptr}}) == "0 t\n1 t\n2 f\n3 t\n4 t\n");
  // 2. AND's left side.
  prog_run_t p2("(fn [b:i32.v] (and.bool.vv\n"
                "  (cmp.gt.i32.vv (div.i32.vv (splat.i32 100) b) (splat.i32 1))"
                "  (cmp.eq.i32.vv b (splat.i32 0))))");
  CHECK(run<uint8_t>(p2, 5, {{b, nullptr}}) ==
        "ERR TY_ERR_DIVZERO row 1: division by zero");
  // 3. A vector if.
  prog_run_t p3("(fn [b:i32.v] (if.i32.v (cmp.eq.i32.vv b (splat.i32 0))\n"
                "  (splat.i32 -1) (div.i32.vv (splat.i32 100) b)))");
  CHECK(run<int32_t>(p3, 5, {{b, nullptr}}) ==
        "0 25\n1 -1\n2 0\n3 -1\n4 100\n");
  // 4. A row not valid.
  prog_run_t p4("(fn [b:i32.v] (div.i32.vv (splat.i32 100) b))");
  const uint8_t fb[] = {0, TY_VEC_NOTVALID, 0, TY_VEC_NOTVALID, 0};
  CHECK(run<int32_t>(p4, 5, {{b, fb}}) ==
        "0 25\n1 notvalid\n2 0\n3 notvalid\n4 100\n");
  // 5. Every row.
  const int32_t zero[] = {0, 0, 0};
  const uint8_t fz[] = {TY_VEC_NOTVALID, 0, 0};
  CHECK(run<int32_t>(p4, 3, {{zero, fz}}) ==
        "ERR TY_ERR_DIVZERO row 1: division by zero");
}

// Verify scalar programs: their arms jump, and their errors, nulls and
// three values are SQL's.
// 1. if: 100 / b where b is not 0, and the arm not taken is not computed.
// 2. AND and OR of each pair of true, false and null; with an error on the
//    right, dropped by false AND, raised by true AND.
// 3. An error beats a null; IS NULL of an error raises; IS NULL of a null
//    is true.
// 4. An overflow, raised as row 0.
TEST_CASE("a scalar run jumps, and gives SQL's answers") {
  // 1. if.
  prog_run_t p1("(fn [b:i32] (if.i32 (cmp.eq.i32 b 0) -1 (div.i32 100 b)))");
  int32_t b = 0;
  CHECK(run<int32_t>(p1, 1, {{&b, nullptr}}, false) == "scalar -1");
  b = 7;
  CHECK(run<int32_t>(p1, 1, {{&b, nullptr}}, false) == "scalar 14");
  // 2. AND and OR.
  prog_run_t pa("(fn [p:bool q:bool] (and.bool p q))");
  prog_run_t po("(fn [p:bool q:bool] (or.bool p q))");
  const char *name[] = {"f", "t", "null"};
  const char *sql_and[3][3] = {
      {"f", "f", "f"}, {"f", "t", "null"}, {"f", "null", "null"}};
  const char *sql_or[3][3] = {
      {"f", "t", "null"}, {"t", "t", "t"}, {"null", "t", "null"}};
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 3; j++) {
      uint8_t x = i == 1, y = j == 1;
      uint8_t fx = 2 == i ? TY_VEC_NULL : 0, fy = 2 == j ? TY_VEC_NULL : 0;
      CAPTURE(name[i]);
      CAPTURE(name[j]);
      CHECK(run<uint8_t>(pa, 1, {{&x, &fx}, {&y, &fy}}, false) ==
            std::string("scalar ") + sql_and[i][j]);
      CHECK(run<uint8_t>(po, 1, {{&x, &fx}, {&y, &fy}}, false) ==
            std::string("scalar ") + sql_or[i][j]);
    }
  }
  prog_run_t pe("(fn [p:bool b:i32] (and.bool p (cmp.gt.i32 (div.i32 1 b) "
                "0)))");
  uint8_t t = 1, f = 0;
  int32_t z = 0;
  CHECK(run<uint8_t>(pe, 1, {{&f, nullptr}, {&z, nullptr}}, false) ==
        "scalar f");
  CHECK(run<uint8_t>(pe, 1, {{&t, nullptr}, {&z, nullptr}}, false) ==
        "ERR TY_ERR_DIVZERO row 0: division by zero");
  // 3. Errors, nulls, IS NULL.
  prog_run_t pn("(fn [a:i32] (isnull.i32 (add.i32 a (div.i32 1 0))))");
  const uint8_t null = TY_VEC_NULL;
  int32_t a = 1;
  CHECK(run<uint8_t>(pn, 1, {{&a, &null}}, false) ==
        "ERR TY_ERR_DIVZERO row 0: division by zero");
  prog_run_t pi("(fn [a:i32] (isnull.i32 a))");
  CHECK(run<uint8_t>(pi, 1, {{&a, &null}}, false) == "scalar t");
  CHECK(run<uint8_t>(pi, 1, {{&a, nullptr}}, false) == "scalar f");
  // 4. An overflow.
  prog_run_t po2("(fn [a:i16] (mul.i16 a a))");
  int16_t big = 200;
  CHECK(run<int16_t>(po2, 1, {{&big, nullptr}}, false) ==
        "ERR TY_ERR_RANGE row 0: result out of range");
}

// Verify let, casts, cond and the IS tests of vectors, and that a run is
// used again with nothing left of the last one.
// 1. let: a value computed once and used twice.
// 2. Casts of vectors: i32 to i16 fails on a row that does not fit; f64 to
//    i32 rounds; bool to i32.
// 3. A vector cond of three arms, and IS TRUE of a vector with a null.
// 4. A run that fails, then one that does not, of the same run; and one
//    with nulls, then one given no flags.
// 5. More rows than the run was made for: TY_ERR_INVALID.
TEST_CASE("a run takes let, casts and cond, and is used again") {
  // 1. let.
  prog_run_t p1("(fn [x:i64.v] (let [y (mul.i64.vv x x)] (add.i64.vv y y)))");
  const int64_t x[] = {3, -4};
  CHECK(run<int64_t>(p1, 2, {{x, nullptr}}) == "0 18\n1 32\n");
  // 2. Casts.
  prog_run_t p2("(fn [x:i32.v] (cast.i32.i16.v x))");
  const int32_t wide[] = {7, 40000, -40000};
  CHECK(run<int16_t>(p2, 3, {{wide, nullptr}}) ==
        "ERR TY_ERR_RANGE row 1: result out of range");
  prog_run_t p3("(fn [d:f64.v] (cast.f64.i32.v d))");
  const double d[] = {2.5, 3.5, -0.4};
  CHECK(run<int32_t>(p3, 3, {{d, nullptr}}) == "0 2\n1 4\n2 0\n");
  prog_run_t p4("(fn [b:bool.v] (cast.bool.i32.v b))");
  const uint8_t bv[] = {1, 0};
  CHECK(run<int32_t>(p4, 2, {{bv, nullptr}}) == "0 1\n1 0\n");
  // 3. cond, IS TRUE.
  prog_run_t p5("(fn [x:i32.v] (cond.i32.v (cmp.lt.i32.vv x (splat.i32 0)) "
                "(splat.i32 -1) (cmp.gt.i32.vv x (splat.i32 0)) (splat.i32 1) "
                "(splat.i32 0)))");
  const int32_t s[] = {-5, 0, 9, 3};
  const uint8_t fs[] = {0, 0, 0, TY_VEC_NULL};
  CHECK(run<int32_t>(p5, 4, {{s, fs}}) == "0 -1\n1 0\n2 1\n3 0\n");
  prog_run_t p6("(fn [b:bool.v] (istrue.bool.v b))");
  const uint8_t fb[] = {0, TY_VEC_NULL};
  CHECK(run<uint8_t>(p6, 2, {{bv, fb}}) == "0 t\n1 f\n");
  // 4. A run again.
  prog_run_t p7("(fn [b:i32.v] (div.i32.vv (splat.i32 10) b))");
  const int32_t z[] = {0, 5}, five[] = {5, 2};
  CHECK(run<int32_t>(p7, 2, {{z, nullptr}}) ==
        "ERR TY_ERR_DIVZERO row 0: division by zero");
  CHECK(run<int32_t>(p7, 2, {{five, nullptr}}) == "0 2\n1 5\n");
  // A run with nulls, then one given no flags: no null is left of the first.
  prog_run_t p8("(fn [x:i32.v] (add.i32.vv x x))");
  const uint8_t nulls[] = {TY_VEC_NULL, TY_VEC_NULL};
  CHECK(run<int32_t>(p8, 2, {{five, nulls}}) == "0 null\n1 null\n");
  CHECK(run<int32_t>(p8, 2, {{five, nullptr}}) == "0 10\n1 4\n");
  prog_run_t p9("(fn [x:i32.v] x)");
  CHECK(run<int32_t>(p9, 2, {{five, nulls}}) == "0 null\n1 null\n");
  CHECK(run<int32_t>(p9, 2, {{five, nullptr}}) == "0 5\n1 2\n");
  // 5. Too many rows.
  std::vector<int32_t> many(65, 1);
  CHECK(run<int32_t>(p7, 65, {{many.data(), nullptr}})
            .starts_with("ERR TY_ERR_INVALID"));
}

// Verify the paths of errors that the cases above do not take.
// 1. A vector operation whose right side failed: its error is raised.
// 2. A vector if whose test failed in a row: that row's error is raised,
//    though its arms do not fail.
// 3. Both sides of a scalar operation fail: the left side's error, as
//    PostgreSQL computes it first.
// 4. A scalar if whose test failed: its error is raised, not an arm's
//    value.
// 5. splat of a failed scalar: every row has its error.
// 6. A vector cast of a null row, which holds a value out of range: no
//    error.
TEST_CASE("a run raises the error of each path") {
  // 1. The right side.
  prog_run_t p1("(fn [x:i32.v y:i32.v] (add.i32.vv x (div.i32.vv x y)))");
  const int32_t x[] = {1, 2, 3}, y[] = {1, 0, 1};
  CHECK(run<int32_t>(p1, 3, {{x, nullptr}, {y, nullptr}}) ==
        "ERR TY_ERR_DIVZERO row 1: division by zero");
  // 2. A vector if's test.
  prog_run_t p2("(fn [x:i32.v y:i32.v] (if.i32.v (cmp.gt.i32.vv (div.i32.vv x "
                "y) (splat.i32 0)) x y))");
  CHECK(run<int32_t>(p2, 3, {{x, nullptr}, {y, nullptr}}) ==
        "ERR TY_ERR_DIVZERO row 1: division by zero");
  // 3. Both sides of a scalar.
  prog_run_t p3("(fn [a:i16] (add.i16 (div.i16 a 0) (mul.i16 300 300)))");
  int16_t a = 1;
  CHECK(run<int16_t>(p3, 1, {{&a, nullptr}}, false) ==
        "ERR TY_ERR_DIVZERO row 0: division by zero");
  prog_run_t p3b("(fn [a:i16] (add.i16 (mul.i16 300 300) (div.i16 a 0)))");
  CHECK(run<int16_t>(p3b, 1, {{&a, nullptr}}, false) ==
        "ERR TY_ERR_RANGE row 0: result out of range");
  // 4. A scalar if's test.
  prog_run_t p4("(fn [b:i32] (if.i32 (cmp.gt.i32 (div.i32 1 b) 0) 1 2))");
  int32_t zero = 0;
  CHECK(run<int32_t>(p4, 1, {{&zero, nullptr}}, false) ==
        "ERR TY_ERR_DIVZERO row 0: division by zero");
  // 5. splat of a failed scalar.
  prog_run_t p5("(fn [b:i32 x:i32.v] (add.i32.vv x (splat.i32 (div.i32 1 "
                "b))))");
  CHECK(run<int32_t>(p5, 3, {{&zero, nullptr}, {x, nullptr}}) ==
        "ERR TY_ERR_DIVZERO row 0: division by zero");
  // 6. A cast of a null row.
  prog_run_t p6("(fn [x:i64.v] (cast.i64.i16.v x))");
  const int64_t big[] = {1, 1000000};
  const uint8_t fb[] = {0, TY_VEC_NULL};
  CHECK(run<int16_t>(p6, 2, {{big, fb}}) == "0 1\n1 null\n");
}

namespace {

/* ty_int128_t as text, for a failed check's message. */
std::string wide_text(ty_int128_t v) {
  const bool neg = v < 0;
  unsigned __int128 u = neg ? -(unsigned __int128)v : (unsigned __int128)v;
  std::string d;
  do {
    d.insert(d.begin(), char('0' + int(u % 10)));
    u /= 10;
  } while (u > 0);
  return neg ? "-" + d : d;
}

/* Run p, a vector program, on n rows of args; the result, or null. */
const ty_result_t *run_raw(prog_run_t &p, uint32_t n,
                           const std::vector<ty_arg_t> &args, ty_result_t &r) {
  return 0 == ty_run(p.run, n, args.data(), &r) ? &r : nullptr;
}

} // namespace

// Verify that a program computes TPC-H's Q1 expressions on decimals, exactly.
// 1. disc_price = price * (100 - discount), and charge = disc_price * (100
//    + tax): scale 2 columns, so scales 4 and 6, with d64's widemul.
// 2. 60 random rows, a null and a not valid row among them.
// 3. Each row is the product in 128 bits; a null row is null.
TEST_CASE("a run computes decimal expressions in 128 bits, exactly") {
  prog_run_t p("(fn [price:d64.v disc:d64.v tax:d64.v]\n"
               "  (mul.d128.vv\n"
               "    (widemul.d64.vv price (sub.d64.vv (splat.d64 100) disc))\n"
               "    (cast.d64.d128.v (add.d64.vv (splat.d64 100) tax))))");
  CHECK(TY_EVAL_D64 == ty_prog_param(p.prog, 0).type);
  CHECK(TY_EVAL_D128 == ty_prog_result(p.prog).type);
  // 1. and 2. The rows.
  const uint32_t n = 60;
  std::vector<int64_t> price(n), disc(n), tax(n);
  std::vector<uint8_t> f(n, 0);
  for (uint32_t i = 0; i < n; i++) {
    price[i] = 90000 + int64_t(i) * 1700000007LL % 99999999999LL;
    disc[i] = i % 11;
    tax[i] = i % 9;
  }
  f[7] = TY_VEC_NULL;
  f[20] = TY_VEC_NOTVALID;
  ty_result_t r;
  REQUIRE(nullptr != run_raw(p, n,
                             {{price.data(), f.data()},
                              {disc.data(), nullptr},
                              {tax.data(), nullptr}},
                             r));
  // 3. The products.
  const ty_int128_t *out = static_cast<const ty_int128_t *>(r.values);
  for (uint32_t i = 0; i < n; i++) {
    if (7 == i) {
      CHECK(0 != (r.flags[i] & TY_VEC_NULL));
    } else if (20 == i) {
      CHECK(0 != (r.flags[i] & TY_VEC_NOTVALID));
    } else {
      const ty_int128_t want =
          (ty_int128_t)price[i] * (100 - disc[i]) * (100 + tax[i]);
      CHECK_MESSAGE(out[i] == want, wide_text(out[i]), " != ", wide_text(want));
      CHECK(0 == r.flags[i]);
    }
  }
}

// Verify decimal compares of both widths, and constants wider than 64 bits.
// 1. d64: x < 5 and x = -7, on rows at the edges.
// 2. d128: x > 10^20, and x >= -(10^30), on rows across the 64-bit halves.
TEST_CASE("a run compares decimals and takes 128-bit constants") {
  prog_run_t a("(fn [x:d64.v] (cmp.lt.d64.vv x (splat.d64 5)))");
  const int64_t x[] = {4, 5, -7, 99999999999999999LL, -99999999999999999LL};
  CHECK(run<uint8_t>(a, 5, {{x, nullptr}}) == "0 t\n1 f\n2 t\n3 f\n4 t\n");
  prog_run_t b(
      "(fn [x:d128.v]\n"
      "  (and.bool.vv (cmp.gt.d128.vv x (splat.d128 100000000000000000000))\n"
      "              (cmp.ge.d128.vv x (splat.d128 "
      "-1000000000000000000000000000000))))");
  const ty_int128_t big = (ty_int128_t)1000000000000000000LL * 100;
  const ty_int128_t y[] = {big, big + 1, -big, big * 1000000000000LL, 0};
  CHECK(run<uint8_t>(b, 5, {{y, nullptr}}) == "0 f\n1 t\n2 f\n3 t\n4 f\n");
}

/*
 * Compare each two of v, which ascends and repeats nothing, by each relation
 * in the engine: the order of their places in v is the right answer.
 * 1. Two scalars; two constants of the program's text, which are text.
 * 2. Two vectors, and a vector with a scalar on either side: all of v with
 *    one value.
 * Returns the number of answers that are wrong.
 */
template <typename T, size_t N>
int wrong_compares(const std::string &type, const T (&v)[N],
                   const char *const (&text)[N]) {
  const char *const rels[] = {"eq", "ne", "lt", "le", "gt", "ge"};
  int wrong = 0;
  for (int rel = 0; rel < 6; rel++) {
    auto holds = [rel](size_t i, size_t j) {
      const bool is[] = {i == j, i != j, i<j, i <= j, i> j, i >= j};
      return is[rel];
    };
    const std::string op = std::string("cmp.") + rels[rel] + "." + type;
    const std::string s = type, vec = type + ".v";
    prog_run_t ss("(fn [x:" + s + " y:" + s + "] (" + op + " x y))");
    prog_run_t vv("(fn [x:" + vec + " y:" + vec + "] (" + op + ".vv x y))");
    prog_run_t vs("(fn [x:" + vec + " y:" + s + "] (" + op + ".vs x y))");
    prog_run_t sv("(fn [x:" + s + " y:" + vec + "] (" + op + ".sv x y))");
    for (size_t j = 0; j < N; j++) {
      const std::vector<T> same(N, v[j]);
      std::string left, right; /* of each i: i rel j, and j rel i */
      for (size_t i = 0; i < N; i++) {
        // 1. Two scalars, and two constants.
        const std::string want = holds(i, j) ? "scalar t" : "scalar f";
        prog_run_t k("(fn [] (" + op + " " + text[i] + " " + text[j] + "))");
        wrong +=
            want !=
            run<uint8_t>(ss, 1, {{&v[i], nullptr}, {&v[j], nullptr}}, false);
        wrong += want != run<uint8_t>(k, 1, {}, false);
        left += std::to_string(i) + (holds(i, j) ? " t\n" : " f\n");
        right += std::to_string(i) + (holds(j, i) ? " t\n" : " f\n");
      }
      // 2. Two vectors, and a vector with a scalar.
      const ty_arg_t all = {v, nullptr}, one = {&v[j], nullptr};
      wrong += left != run<uint8_t>(vv, N, {all, {same.data(), nullptr}});
      wrong += left != run<uint8_t>(vs, N, {all, one});
      wrong += right != run<uint8_t>(sv, N, {one, all});
    }
  }
  return wrong;
}

// Verify the six compares of two decimals, scalars above all, by values
// whose order is known: a scalar of the engine is compared by code of its
// own, and not by the vectors' kernels.
// 1. d64: the largest value of each sign, and values whose low 32 bits
//    order them wrongly.
// 2. d128: the same, by the low 64 bits.
// 3. A null scalar: the result is null.
TEST_CASE("a run compares two decimals in every form") {
  // 1. d64.
  const int64_t v[] = {
      -99999999999999999LL, -4294967297LL,      -2, -1, 0, 1, 5, 4294967296LL,
      4294967298LL,         99999999999999999LL};
  const char *const vt[] = {"-99999999999999999",
                            "-4294967297",
                            "-2",
                            "-1",
                            "0",
                            "1",
                            "5",
                            "4294967296",
                            "4294967298",
                            "99999999999999999"};
  CHECK(0 == wrong_compares("d64", v, vt));
  // 2. d128.
  const ty_int128_t two64 = (ty_int128_t)1 << 64, top = TY_DEC128_MAX_VALUE;
  const ty_int128_t w[] = {-top, -two64 - 1, -2,    -1,        0,
                           1,    5,          two64, two64 + 2, top};
  const char *const wt[] = {"-999999999999999999999999999999999999",
                            "-18446744073709551617",
                            "-2",
                            "-1",
                            "0",
                            "1",
                            "5",
                            "18446744073709551616",
                            "18446744073709551618",
                            "999999999999999999999999999999999999"};
  CHECK(0 == wrong_compares("d128", w, wt));
  // 3. A null scalar.
  const uint8_t null = TY_VEC_NULL;
  prog_run_t a("(fn [x:d64 y:d64] (cmp.lt.d64 x y))");
  CHECK(run<uint8_t>(a, 1, {{v, nullptr}, {v, &null}}, false) == "scalar null");
  prog_run_t b("(fn [x:d128 y:d128] (cmp.ge.d128 x y))");
  CHECK(run<uint8_t>(b, 1, {{w, &null}, {w, nullptr}}, false) == "scalar null");
}

// Verify that a decimal that leaves its type is an error only where a row
// needs it, as the integers' are.
// 1. d64: 99999999999999999 + 1 fails in row 3; a null row there is no error.
// 2. d64 times d64 past 17 digits fails; widemul does not.
// 3. d128: past 36 digits fails.
TEST_CASE("a run raises a decimal's range error where a row needs it") {
  prog_run_t a("(fn [x:d64.v y:d64.v] (add.d64.vv x y))");
  int64_t x[] = {1, 2, 3, 99999999999999999LL, 5}, y[] = {1, 1, 1, 1, 1};
  CHECK(run<int64_t>(a, 5, {{x, nullptr}, {y, nullptr}})
            .starts_with("ERR TY_ERR_RANGE row 3"));
  const uint8_t nul[] = {0, 0, 0, TY_VEC_NULL, 0};
  CHECK(run<int64_t>(a, 5, {{x, nul}, {y, nullptr}}) ==
        "0 2\n1 3\n2 4\n3 null\n4 6\n");
  prog_run_t m("(fn [x:d64.v y:d64.v] (mul.d64.vv x y))");
  // 10^8 * 10^8 has 17 digits and fits; 10^9 * 10^8 has 18 and does not.
  int64_t big[] = {100000000, 100000000}, bigger[] = {1000000000, 100000000};
  CHECK(run<int64_t>(m, 2, {{big, nullptr}, {big, nullptr}}) ==
        "0 10000000000000000\n1 10000000000000000\n");
  CHECK(run<int64_t>(m, 2, {{bigger, nullptr}, {big, nullptr}})
            .starts_with("ERR TY_ERR_RANGE row 0"));
  prog_run_t w("(fn [x:d64.v y:d64.v] (widemul.d64.vv x y))");
  ty_result_t r;
  REQUIRE(nullptr != run_raw(w, 2, {{big, nullptr}, {big, nullptr}}, r));
  CHECK(static_cast<const ty_int128_t *>(r.values)[1] ==
        (ty_int128_t)10000000000000000LL);
  prog_run_t d("(fn [x:d128.v] (add.d128.vv x x))");
  const ty_int128_t top = TY_DEC128_MAX_VALUE;
  CHECK(run<int64_t>(d, 1, {{&top, nullptr}})
            .starts_with("ERR TY_ERR_RANGE row 0"));
}

// Verify scalars of decimals, if, cond and the IS tests.
// 1. Scalar add, mul and widemul, and an error from a scalar.
// 2. A vector if of d128, and IS NULL of a d64.
TEST_CASE("a run takes scalar decimals, if and IS NULL") {
  prog_run_t a("(fn [x:d64 y:d64] (mul.d64 x y))");
  int64_t x = 12, y = 12;
  CHECK(run<int64_t>(a, 1, {{&x, nullptr}, {&y, nullptr}}, false) ==
        "scalar 144");
  x = 1000000000, y = 100000000;
  CHECK(run<int64_t>(a, 1, {{&x, nullptr}, {&y, nullptr}}, false)
            .starts_with("ERR TY_ERR_RANGE"));
  prog_run_t w("(fn [x:d64 y:d64] (widemul.d64 x y))");
  x = y = 99999999999999999LL;
  ty_result_t r;
  REQUIRE(nullptr != run_raw(w, 1, {{&x, nullptr}, {&y, nullptr}}, r));
  ty_int128_t got;
  memcpy(&got, r.values, sizeof got);
  CHECK(got == (ty_int128_t)99999999999999999LL * 99999999999999999LL);
  prog_run_t s("(fn [c:bool.v a:d128.v b:d128.v] (if.d128.v c a b))");
  const uint8_t c[] = {1, 0, 1};
  const ty_int128_t av[] = {(ty_int128_t)1 << 90, 2, 3},
                    bv[] = {4, (ty_int128_t)1 << 100, 6};
  REQUIRE(nullptr !=
          run_raw(s, 3, {{c, nullptr}, {av, nullptr}, {bv, nullptr}}, r));
  const ty_int128_t *o = static_cast<const ty_int128_t *>(r.values);
  CHECK(o[0] == av[0]);
  CHECK(o[1] == bv[1]);
  CHECK(o[2] == av[2]);
  prog_run_t n("(fn [x:d64.v] (isnull.d64.v x))");
  const int64_t v[] = {1, 2};
  const uint8_t nf[] = {0, TY_VEC_NULL};
  CHECK(run<uint8_t>(n, 2, {{v, nf}}) == "0 f\n1 t\n");
}

// Verify a scalar operand, on either side, of the values that the random
// programs do not take, and its errors and nulls row by row.
// 1. x - 10 and 100 / x: the order of the operands is kept; a row that
//    divides by 0 fails alone.
// 2. A null scalar: every row is null, and a row that failed still fails.
// 3. A failed scalar: the lowest valid row has its error, and not a's own
//    if the scalar is the left operand; a's own first if it is the right.
// 4. Decimals: 1 - d and p * (1 - d) at their scales, a product that has 18
//    digits, and one in 128 bits.
// 5. d128: k - x, x * k and a compare turned around.
TEST_CASE("a run takes a scalar operand on either side") {
  const int32_t x[] = {4, 0, 200}, k0 = 0, k1 = 1;
  const uint8_t null = TY_VEC_NULL;
  // 1. The order.
  prog_run_t sub("(fn [x:i32.v] (sub.i32.vs x 10))");
  CHECK(run<int32_t>(sub, 3, {{x, nullptr}}) == "0 -6\n1 -10\n2 190\n");
  prog_run_t div("(fn [x:i32.v] (div.i32.sv 100 x))");
  CHECK(run<int32_t>(div, 3, {{x, nullptr}}) ==
        "ERR TY_ERR_DIVZERO row 1: division by zero");
  const uint8_t fx[] = {0, TY_VEC_NOTVALID, 0};
  CHECK(run<int32_t>(div, 3, {{x, fx}}) == "0 25\n1 notvalid\n2 0\n");
  // 2. A null scalar.
  prog_run_t nul("(fn [x:i32.v k:i32] (add.i32.vs x k))");
  CHECK(run<int32_t>(nul, 3, {{x, fx}, {&k1, &null}}) ==
        "0 null\n1 notvalid\n2 null\n");
  prog_run_t both("(fn [x:i32.v k:i32] (add.i32.sv k (div.i32.sv 1 x)))");
  CHECK(run<int32_t>(both, 3, {{x, nullptr}, {&k1, &null}}) ==
        "ERR TY_ERR_DIVZERO row 1: division by zero");
  // 3. A failed scalar: 1 / 0, and rows that overflow.
  const int32_t big[] = {INT32_MAX, INT32_MAX, 1};
  const uint8_t fb[] = {TY_VEC_NOTVALID, 0, 0};
  prog_run_t left("(fn [x:i32.v k:i32] (add.i32.sv (div.i32 1 k) "
                  "(add.i32.vs x 1)))");
  CHECK(run<int32_t>(left, 3, {{big, fb}, {&k0, nullptr}}) ==
        "ERR TY_ERR_DIVZERO row 1: division by zero");
  prog_run_t right("(fn [x:i32.v k:i32] (cmp.lt.i32.vs (add.i32.vs x 1) "
                   "(div.i32 1 k)))");
  CHECK(run<uint8_t>(right, 3, {{big, fb}, {&k0, nullptr}}) ==
        "ERR TY_ERR_RANGE row 1: result out of range");
  // 4. Decimals of 64 bits.
  const int64_t p[] = {1000, 250, -99999999999999999LL}, d[] = {10, 0, 99};
  prog_run_t disc("(fn [p:d64.v d:d64.v] (mul.d64.vv p (sub.d64.sv 100 d)))");
  CHECK(run<int64_t>(disc, 3, {{p, nullptr}, {d, nullptr}}) ==
        "0 90000\n1 25000\n2 -99999999999999999\n");
  prog_run_t past("(fn [p:d64.v] (mul.d64.sv 10 p))");
  CHECK(run<int64_t>(past, 3, {{p, nullptr}}) ==
        "ERR TY_ERR_RANGE row 2: result out of range");
  prog_run_t wide("(fn [p:d64.v] (widemul.d64.sv 10 p))");
  ty_result_t r;
  REQUIRE(nullptr != run_raw(wide, 3, {{p, nullptr}}, r));
  CHECK(static_cast<const ty_int128_t *>(r.values)[2] ==
        (ty_int128_t)p[2] * 10);
  prog_run_t wide_null("(fn [p:d64.v k:d64] (widemul.d64.vs p k))");
  REQUIRE(nullptr != run_raw(wide_null, 3, {{p, nullptr}, {&p[0], &null}}, r));
  CHECK(TY_VEC_NULL == r.flags[2]);
  // 5. Decimals of 128 bits.
  const ty_int128_t top = TY_DEC128_MAX_VALUE, w[] = {top, 0, -5};
  prog_run_t from("(fn [x:d128.v k:d128] (sub.d128.sv k x))");
  REQUIRE(nullptr != run_raw(from, 2, {{w, nullptr}, {&top, nullptr}}, r));
  CHECK(static_cast<const ty_int128_t *>(r.values)[0] == 0);
  CHECK(static_cast<const ty_int128_t *>(r.values)[1] == top);
  CHECK(run<int64_t>(from, 3, {{w, nullptr}, {&top, nullptr}})
            .starts_with("ERR TY_ERR_RANGE row 2"));
  prog_run_t cmp("(fn [x:d128.v] (cmp.lt.d128.sv -5 (mul.d128.vs x 1)))");
  CHECK(run<uint8_t>(cmp, 3, {{w, nullptr}}) == "0 t\n1 t\n2 f\n");
}
