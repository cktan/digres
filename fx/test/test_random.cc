/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_random.cc -- random pipelines against a plain loop. A draw makes rows
 * and the text of a plan from a seed: a filter, calcs, keys, and aggregates
 * or columns to give. The loop here computes what the plan must give, or the
 * error it must fail with, from rules of its own: it calls neither fx nor ty.
 * FX_PIPE_SEED is the seed of the first draw, and FX_PIPE_DRAWS their number,
 * to run one draw again, or many.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "doctest.h"
#include "fake_spill.h"
#include "fx.h"
#include "mem_source.h"

namespace {

/* A deterministic stream of numbers (splitmix64): seeds in a row give
 * streams that have nothing in common. */
struct rng_t {
  uint64_t s;
  /* The next number of the stream. */
  uint64_t next() {
    uint64_t z = (s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
  }
  /* A number under n. */
  uint32_t below(uint32_t n) { return static_cast<uint32_t>(next() % n); }
  /* True once in n times. */
  bool one_in(uint32_t n) { return 0 == below(n); }
};

/* A value: an integer, a bool or a decimal in i, a float in d. */
struct value_t {
  bool null = false;
  ty_int128_t i = 0;
  double d = 0;
};

/* A type of the plans: its name, and the least and the most it holds. */
struct type_info_t {
  fx_type_t type;
  const char *name;
  ty_int128_t min, max;
};

/* 10 to the power n. */
constexpr ty_int128_t pow10_of(int n) {
  ty_int128_t v = 1;
  while (n-- > 0)
    v *= 10;
  return v;
}

const type_info_t TYPES[] = {
    {TY_EVAL_I16, "i16", INT16_MIN, INT16_MAX},
    {TY_EVAL_I32, "i32", INT32_MIN, INT32_MAX},
    {TY_EVAL_I64, "i64", INT64_MIN, INT64_MAX},
    {TY_EVAL_F32, "f32", 0, 0},
    {TY_EVAL_F64, "f64", 0, 0},
    {TY_EVAL_BOOL, "bool", 0, 1},
    {TY_EVAL_D64, "d64", 1 - pow10_of(17), pow10_of(17) - 1},
    {TY_EVAL_D128, "d128", 1 - pow10_of(36), pow10_of(36) - 1},
};

/* What the table above says of a type. */
const type_info_t &info_of(fx_type_t type) {
  for (const type_info_t &t : TYPES) {
    if (t.type == type)
      return t;
  }
  REQUIRE(false);
  return TYPES[0];
}

bool is_float(fx_type_t t) { return TY_EVAL_F32 == t || TY_EVAL_F64 == t; }
bool is_int(fx_type_t t) {
  return TY_EVAL_I16 == t || TY_EVAL_I32 == t || TY_EVAL_I64 == t;
}

/* The decimal digits of v. */
std::string digits_of(ty_int128_t v) {
  const bool neg = v < 0;
  unsigned __int128 u = neg ? -static_cast<unsigned __int128>(v) : v;
  std::string s;
  do {
    s.insert(s.begin(), static_cast<char>('0' + static_cast<int>(u % 10)));
    u /= 10;
  } while (u != 0);
  return neg ? "-" + s : s;
}

/* A value as text, every bit of it, for a compare: a NaN is any NaN. */
std::string text_of(fx_type_t type, const value_t &v) {
  if (v.null)
    return "null";
  if (!is_float(type))
    return digits_of(v.i);
  if (isnan(v.d))
    return "nan";
  char buf[64];
  snprintf(buf, sizeof(buf), "%a", v.d);
  return buf;
}

/* The order of two values, neither null: a NaN is equal to a NaN, and above
 * each number, as in PostgreSQL. */
int compare(fx_type_t type, const value_t &a, const value_t &b) {
  if (!is_float(type))
    return a.i < b.i ? -1 : a.i > b.i;
  if (isnan(a.d) || isnan(b.d))
    return static_cast<int>(isnan(a.d)) - static_cast<int>(isnan(b.d));
  return a.d < b.d ? -1 : a.d > b.d;
}

/* ---- expressions ---- */

/* One operation on columns or constants: enough to make each kind of
 * column, null and error. A deeper expression is ty's to test, and a calc
 * that reads a calc is one here. */
struct expr_t {
  enum kind_t { SPLAT, ARITH, CMP, ISNULL, NOT, AND, OR, IF, WIDEN } kind;
  fx_type_t type; /* of the operands */
  char op = 0;    /* + - * / % of ARITH; < l > g = ! of CMP */
  int a = -1;     /* a column, or -1 */
  int b = -1;     /* a column, or -1 for the constant k */
  value_t k;
  std::vector<expr_t> kids; /* of NOT, AND, OR; IF has its test */
};

/* The name of column c in a plan's text. */
std::string col_name(int c) { return "c" + std::to_string(c); }

/* A constant of a type, as the text of a program. */
std::string const_text(fx_type_t type, const value_t &v) {
  if (TY_EVAL_BOOL == type)
    return v.i != 0 ? "true" : "false";
  if (!is_float(type))
    return digits_of(v.i);
  char buf[64];
  snprintf(buf, sizeof(buf), "%.1f", v.d);
  return buf;
}

/* The text of an expression. */
std::string expr_text(const expr_t &e) {
  const std::string t = info_of(e.type).name;
  const std::string a = e.a >= 0 ? col_name(e.a) : "";
  const std::string b = e.b >= 0 ? col_name(e.b) : const_text(e.type, e.k);
  const std::string shape = e.b >= 0 ? ".vv " : ".vs ";
  switch (e.kind) {
  case expr_t::SPLAT:
    return "(splat." + t + " " + b + ")";
  case expr_t::ARITH: {
    const char *name = '+' == e.op   ? "add."
                       : '-' == e.op ? "sub."
                       : '*' == e.op ? "mul."
                       : '/' == e.op ? "div."
                                     : "mod.";
    return "(" + (name + t) + shape + a + " " + b + ")";
  }
  case expr_t::CMP: {
    const char *name = '<' == e.op   ? "cmp.lt."
                       : 'l' == e.op ? "cmp.le."
                       : '>' == e.op ? "cmp.gt."
                       : 'g' == e.op ? "cmp.ge."
                       : '=' == e.op ? "cmp.eq."
                                     : "cmp.ne.";
    return "(" + (name + t) + shape + a + " " + b + ")";
  }
  case expr_t::ISNULL:
    return "(isnull." + t + ".v " + a + ")";
  case expr_t::NOT:
    return "(not.bool.v " + expr_text(e.kids[0]) + ")";
  case expr_t::AND:
  case expr_t::OR:
    return std::string(expr_t::AND == e.kind ? "(and" : "(or") + ".bool.vv " +
           expr_text(e.kids[0]) + " " + expr_text(e.kids[1]) + ")";
  case expr_t::IF:
    return "(if." + t + ".v " + expr_text(e.kids[0]) + " " + a + " " +
           (e.b >= 0 ? b : "(splat." + t + " " + b + ")") + ")";
  case expr_t::WIDEN:
    return "(cast.d64.d128.v " + a + ")";
  }
  return "";
}

/* The type of an expression's value. */
fx_type_t expr_type(const expr_t &e) {
  switch (e.kind) {
  case expr_t::SPLAT:
  case expr_t::ARITH:
  case expr_t::IF:
    return e.type;
  case expr_t::WIDEN:
    return TY_EVAL_D128;
  default:
    return TY_EVAL_BOOL;
  }
}

using row_t = std::vector<value_t>;

/* a op b of a type, neither null, into out: TY_OK, or why it fails. */
ty_errnum_t arith(fx_type_t type, char op, const value_t &a, const value_t &b,
                  value_t &out) {
  if (is_float(type)) {
    // The draws have no infinity, and no value that makes one.
    const auto run = [op](auto x, auto y) -> double {
      return '+' == op ? x + y : '-' == op ? x - y : x * y;
    };
    out.d = TY_EVAL_F32 == type
                ? run(static_cast<float>(a.d), static_cast<float>(b.d))
                : run(a.d, b.d);
    return TY_OK;
  }
  if (('/' == op || '%' == op) && 0 == b.i)
    return TY_ERR_DIVZERO;
  bool over = false;
  switch (op) {
  case '+':
    over = __builtin_add_overflow(a.i, b.i, &out.i);
    break;
  case '-':
    over = __builtin_sub_overflow(a.i, b.i, &out.i);
    break;
  case '*':
    over = __builtin_mul_overflow(a.i, b.i, &out.i);
    break;
  case '/':
    out.i = a.i / b.i;
    break;
  default:
    out.i = a.i % b.i;
    break;
  }
  const type_info_t &t = info_of(type);
  return over || out.i < t.min || out.i > t.max ? TY_ERR_RANGE : TY_OK;
}

/* The value of e for a row into out: TY_OK, or why it fails. */
ty_errnum_t eval(const expr_t &e, const row_t &row, value_t &out) {
  out = value_t{};
  const value_t a = e.a >= 0 ? row[e.a] : value_t{};
  const value_t b = e.b >= 0 ? row[e.b] : e.k;
  value_t x, y;
  for (size_t k = 0; k < e.kids.size(); ++k) {
    const ty_errnum_t err = eval(e.kids[k], row, 0 == k ? x : y);
    if (TY_OK != err)
      return err;
  }
  switch (e.kind) {
  case expr_t::SPLAT:
    out = e.k;
    return TY_OK;
  case expr_t::WIDEN:
    out = a;
    return TY_OK;
  case expr_t::ARITH:
    out.null = a.null || b.null;
    return out.null ? TY_OK : arith(e.type, e.op, a, b, out);
  case expr_t::CMP: {
    out.null = a.null || b.null;
    if (out.null)
      return TY_OK;
    const int c = compare(e.type, a, b);
    out.i = '<' == e.op   ? c < 0
            : 'l' == e.op ? c <= 0
            : '>' == e.op ? c > 0
            : 'g' == e.op ? c >= 0
            : '=' == e.op ? c == 0
                          : c != 0;
    return TY_OK;
  }
  case expr_t::ISNULL:
    out.i = a.null;
    return TY_OK;
  case expr_t::NOT:
    out.null = x.null;
    out.i = !x.i;
    return TY_OK;
  case expr_t::AND:
  case expr_t::OR: {
    // False decides an AND, and true an OR, whatever the other side is.
    const bool decides = expr_t::OR == e.kind;
    if ((!x.null && decides == (x.i != 0)) ||
        (!y.null && decides == (y.i != 0))) {
      out.i = decides;
      return TY_OK;
    }
    out.null = x.null || y.null;
    out.i = !decides;
    return TY_OK;
  }
  case expr_t::IF:
    out = !x.null && x.i != 0 ? a : b;
    return TY_OK;
  }
  return TY_OK;
}

/* ---- a draw ---- */

/* A batch's column as the source gives it: its rows are a dictionary's, or
 * flat, perhaps at an address that is 8 bytes past a multiple of 16. */
enum form_t { FLAT, SKEWED, DICT };

/* A draw: the rows, and the plan as its text and as what the text means. */
struct draw_t {
  std::vector<fx_type_t> types; /* the source's columns, then the calcs */
  size_t nsrc = 0;
  std::vector<row_t> rows; /* the source's columns alone */
  std::vector<uint8_t> dead;
  bool has_filter = false;
  expr_t filter;
  std::vector<expr_t> calcs;
  std::vector<int> keys, outs;
  std::vector<fx_agg_t> aggs;
  std::string text;
};

/* The columns of d, from 0 to n - 1, that ok takes. */
template <class F> std::vector<int> cols_of(const draw_t &d, size_t n, F ok) {
  std::vector<int> v;
  for (size_t c = 0; c < n; ++c) {
    if (ok(d.types[c]))
      v.push_back(static_cast<int>(c));
  }
  return v;
}

/* A random value of a type: from a small pool, so that keys repeat and
 * compares are close, with the ends of the type once in wide draws. */
value_t random_value(rng_t &rng, fx_type_t type, uint32_t range, bool wide) {
  value_t v;
  if (is_float(type)) {
    // Halves: a product of a few is exact in an f64, and no sum overflows.
    const double specials[] = {-0.0, 0.0, NAN};
    v.d = rng.one_in(10) ? specials[rng.below(3)]
                         : (static_cast<double>(rng.below(4001)) - 2000) / 2;
    return v;
  }
  const type_info_t &t = info_of(type);
  if (TY_EVAL_BOOL == type)
    v.i = rng.below(2);
  else if (wide && rng.one_in(30))
    v.i = rng.one_in(2) ? t.min : t.max;
  else
    v.i = static_cast<ty_int128_t>(rng.below(range)) - range / 3;
  return v;
}

/* A compare, an isnull, or a bool column, of the columns 0 to n - 1. */
expr_t random_test(rng_t &rng, const draw_t &d, size_t n) {
  expr_t e;
  e.a = static_cast<int>(rng.below(static_cast<uint32_t>(n)));
  e.type = d.types[e.a];
  if (rng.one_in(6)) {
    e.kind = expr_t::ISNULL;
    return e;
  }
  e.kind = expr_t::CMP;
  e.op = "<l>g=!"[rng.below(6)];
  const auto same = cols_of(d, n, [&](fx_type_t t) { return t == e.type; });
  if (rng.one_in(3))
    e.b = same[rng.below(static_cast<uint32_t>(same.size()))];
  do {
    e.k = random_value(rng, e.type, 100, false);
  } while (isnan(e.k.d)); // no constant is a NaN
  return e;
}

/* A test, or two of them joined, or one turned around. */
expr_t random_bool(rng_t &rng, const draw_t &d, size_t n) {
  const uint32_t k = rng.below(8);
  if (k < 4)
    return random_test(rng, d, n);
  expr_t e;
  e.type = TY_EVAL_BOOL;
  e.kind = k < 6 ? expr_t::AND : k < 7 ? expr_t::OR : expr_t::NOT;
  e.kids.push_back(random_test(rng, d, n));
  if (expr_t::NOT != e.kind)
    e.kids.push_back(random_test(rng, d, n));
  return e;
}

/* A calc of the columns made so far. */
expr_t random_calc(rng_t &rng, const draw_t &d) {
  const size_t n = d.types.size();
  const uint32_t pick = rng.below(10);
  if (pick < 2)
    return random_bool(rng, d, n);
  expr_t e;
  e.a = static_cast<int>(rng.below(static_cast<uint32_t>(n)));
  e.type = d.types[e.a];
  const auto same = cols_of(d, n, [&](fx_type_t t) { return t == e.type; });
  if (rng.one_in(2))
    e.b = same[rng.below(static_cast<uint32_t>(same.size()))];
  do {
    e.k = random_value(rng, e.type, 50, false);
  } while (isnan(e.k.d));
  if (TY_EVAL_D64 == e.type && 2 == pick) {
    e.kind = expr_t::WIDEN;
    e.b = -1; // it reads one column: needed_calcs() takes b for a read
  } else if (3 == pick) {
    e.kind = expr_t::SPLAT;
    e.a = e.b = -1;
  } else if (pick < 6 || TY_EVAL_BOOL == e.type) {
    e.kind = expr_t::IF;
    e.kids.push_back(random_test(rng, d, n));
  } else {
    e.kind = expr_t::ARITH;
    // A division is rare, as most columns have a zero.
    e.op = is_int(e.type) && rng.one_in(6) ? "/%"[rng.below(2)]
                                           : "+-*"[rng.below(3)];
  }
  return e;
}

/* Make a draw from a seed.
 * 1. Draw the columns' types and the rows: a share of nulls and of dead rows,
 *    both none in many draws.
 * 2. Draw a filter of the source's columns, or none.
 * 3. Draw calcs, each of the columns before it.
 * 4. Draw what the plan gives: columns, aggregates, or keys and aggregates.
 * 5. Write the plan's text. */
draw_t make_draw(uint64_t seed) {
  rng_t rng{seed};
  draw_t d;
  // 1.
  d.nsrc = 1 + rng.below(6);
  for (size_t c = 0; c < d.nsrc; ++c)
    d.types.push_back(TYPES[rng.below(8)].type);
  const uint32_t sizes[] = {0, 1, 40, 700, 3000, 12000};
  const uint32_t top = sizes[rng.below(6)];
  const uint32_t n = 0 == top ? 0 : 1 + rng.below(top);
  const uint32_t ranges[] = {3, 40, 1000, 30000};
  const uint32_t range = ranges[rng.below(4)];
  const uint32_t shares[] = {0, 0, 50, 3};
  const uint32_t nulls = shares[rng.below(4)], deads = shares[rng.below(4)];
  const bool wide = rng.one_in(4);
  for (uint32_t r = 0; r < n; ++r) {
    row_t row;
    for (size_t c = 0; c < d.nsrc; ++c) {
      row.push_back(random_value(rng, d.types[c], range, wide));
      row.back().null = nulls > 0 && rng.one_in(nulls);
    }
    d.rows.push_back(std::move(row));
    d.dead.push_back(deads > 0 && rng.one_in(deads));
  }
  // 2.
  d.has_filter = !rng.one_in(4);
  if (d.has_filter)
    d.filter = random_bool(rng, d, d.nsrc);
  // 3.
  for (uint32_t k = rng.below(4); k > 0; --k) {
    d.calcs.push_back(random_calc(rng, d));
    d.types.push_back(expr_type(d.calcs.back()));
  }
  // 4.
  const uint32_t ncols = static_cast<uint32_t>(d.types.size());
  const auto keyable = cols_of(
      d, ncols, [](fx_type_t t) { return is_int(t) || TY_EVAL_BOOL == t; });
  const uint32_t shape = rng.below(4); // 0: columns; 1: one row; else groups
  if (0 == shape) {
    for (uint32_t k = 1 + rng.below(4); k > 0; --k)
      d.outs.push_back(static_cast<int>(rng.below(ncols)));
  } else {
    for (uint32_t k = 1 + rng.below(3); shape > 1 && !keyable.empty() && k > 0;
         --k)
      d.keys.push_back(
          keyable[rng.below(static_cast<uint32_t>(keyable.size()))]);
    const uint32_t least = d.keys.empty() ? 1 : 0;
    for (uint32_t k = least + rng.below(5); k > 0; --k) {
      const int c = static_cast<int>(rng.below(ncols));
      const fx_type_t t = d.types[c];
      const uint32_t what = rng.below(6); // 2 and 5 are a sum
      if (0 == what)
        d.aggs.push_back({FX_AGG_COUNT_STAR, -1});
      else if (1 == what || TY_EVAL_BOOL == t)
        d.aggs.push_back({FX_AGG_COUNT, c});
      else if ((2 == what || 5 == what) && !is_float(t) && TY_EVAL_I64 != t)
        d.aggs.push_back({FX_AGG_SUM, c});
      else
        d.aggs.push_back({3 == what ? FX_AGG_MIN : FX_AGG_MAX, c});
    }
  }
  // 5.
  d.text = "(plan [";
  for (size_t c = 0; c < d.nsrc; ++c)
    d.text += (c > 0 ? " " : "") + col_name(static_cast<int>(c)) + ":" +
              info_of(d.types[c]).name;
  d.text += "]";
  if (d.has_filter)
    d.text += "\n (filter " + expr_text(d.filter) + ")";
  for (size_t k = 0; k < d.calcs.size(); ++k)
    d.text += "\n (calc " + col_name(static_cast<int>(d.nsrc + k)) + " " +
              expr_text(d.calcs[k]) + ")";
  d.text +=
      d.keys.empty() ? d.outs.empty() ? "\n (agg" : "\n (out" : "\n (group [";
  for (size_t k = 0; k < d.keys.size(); ++k)
    d.text += (k > 0 ? " " : "") + col_name(d.keys[k]);
  if (!d.keys.empty())
    d.text += "]";
  for (int c : d.outs)
    d.text += " " + col_name(c);
  const char *names[] = {"count", "count", "sum", "min", "max"};
  for (const fx_agg_t &a : d.aggs)
    d.text += std::string(" (") + names[a.kind] +
              (a.col >= 0 ? " " + col_name(a.col) : "") + ")";
  d.text += "))";
  return d;
}

/* Append the bytes of a value of a type to out. Under a null or a dead row is
 * the type's largest value, which an operation that reads it would trip on. */
void put_value(fx_type_t type, const value_t &v, bool junk,
               std::vector<uint8_t> &out) {
  const ty_int128_t i = junk ? info_of(type).max : v.i;
  const float f = static_cast<float>(junk ? 3e38 : v.d);
  const double d = junk ? 1e308 : v.d;
  const int width = TY_EVAL_BOOL == type                         ? 1
                    : TY_EVAL_I16 == type                        ? 2
                    : TY_EVAL_I32 == type || TY_EVAL_F32 == type ? 4
                    : TY_EVAL_D128 == type                       ? 16
                                                                 : 8;
  const void *p = TY_EVAL_F32 == type   ? static_cast<const void *>(&f)
                  : TY_EVAL_F64 == type ? static_cast<const void *>(&d)
                                        : &i; // the low bytes come first
  const uint8_t *b = static_cast<const uint8_t *>(p);
  out.insert(out.end(), b, b + width);
}

/* The column c of the rows from to to - 1, in a form. A dictionary has each
 * distinct value once and one that no row has; the code of a dead row may
 * be past its end. */
mem_col_t make_col(const draw_t &d, size_t c, uint32_t from, uint32_t to,
                   form_t form, rng_t &rng) {
  const fx_type_t type = d.types[c];
  mem_col_t m;
  m.n = to - from;
  if (SKEWED == form) {
    m.skew = 8;
    m.values.resize(8);
  }
  std::map<std::string, uint16_t> places;
  if (DICT == form)
    put_value(type, {}, true, m.values);
  bool any_null = false;
  for (uint32_t r = from; r < to; ++r) {
    const value_t &v = d.rows[r][c];
    any_null |= v.null;
    m.flags.push_back(v.null ? TY_VEC_NULL : 0);
    const bool junk = v.null || d.dead[r];
    if (DICT != form) {
      put_value(type, v, junk, m.values);
    } else if (junk) {
      m.codes.push_back(d.dead[r] && rng.one_in(2) ? UINT16_MAX : 0);
    } else {
      const auto [it, fresh] = places.emplace(
          text_of(type, v), static_cast<uint16_t>(places.size() + 1));
      if (fresh)
        put_value(type, v, false, m.values);
      m.codes.push_back(it->second);
    }
  }
  if (DICT == form)
    m.dict_n = static_cast<uint32_t>(places.size() + 1);
  if (!any_null)
    m.flags.clear();
  return m;
}

/* A source of a draw's rows, size a batch, each column of each batch in a
 * random form. */
mem_source_t make_source(const draw_t &d, uint32_t size, rng_t &rng) {
  mem_source_t s;
  const uint32_t n = static_cast<uint32_t>(d.rows.size());
  for (uint32_t from = 0; from < n; from += size) {
    const uint32_t to = std::min(n, from + size);
    mem_batch_t b;
    b.n = to - from;
    for (size_t c = 0; c < d.nsrc; ++c)
      b.cols.push_back(
          make_col(d, c, from, to, static_cast<form_t>(rng.below(3)), rng));
    for (uint32_t r = from; r < to; ++r) {
      if (d.dead[r]) {
        b.dead.assign(to - from, 0);
        for (uint32_t i = from; i < to; ++i)
          b.dead[i - from] = d.dead[i] ? TY_VEC_NOTVALID : 0;
        break;
      }
    }
    s.batches.push_back(std::move(b));
  }
  return s;
}

/* ---- the loop ---- */

/* What a plan gives: its rows as text, and how it ends. */
struct outcome_t {
  std::vector<std::string> rows;
  ty_errnum_t err = TY_OK;
  uint32_t err_row = 0; /* in its batch; of a sum's error, 0 */
  bool at_end = false;  /* every row was read: an error is a sum's */
  uint64_t rows_in = 0, removed = 0;
};

/* A sum is kept in two parts, of this many and of ones: many values of 36
 * digits pass 128 bits, and may come back. */
constexpr ty_int128_t SUM_UNIT = pow10_of(18);

/* One aggregate of a group, as the loop keeps it. */
struct acc_t {
  int64_t count = 0;
  value_t v; /* the min or the max; of a sum, the ones */
  ty_int128_t units = 0;
};

/* Add a row's value to an aggregate. */
void add_to(acc_t &acc, const fx_agg_t &agg, const draw_t &d,
            const row_t &row) {
  if (FX_AGG_COUNT_STAR == agg.kind) {
    ++acc.count;
    return;
  }
  const value_t &v = row[agg.col];
  if (v.null)
    return;
  if (FX_AGG_SUM == agg.kind) {
    acc.units += v.i / SUM_UNIT;
    acc.v.i += v.i % SUM_UNIT;
  } else if (FX_AGG_COUNT != agg.kind) {
    // Of two that are equal the later stays, as PostgreSQL's functions do.
    const int c = compare(d.types[agg.col], v, acc.v);
    if (0 == acc.count || (FX_AGG_MIN == agg.kind ? c <= 0 : c >= 0))
      acc.v = v;
  }
  ++acc.count;
}

/* An aggregate's result as text, or an error for a sum past 36 digits. */
std::string acc_text(const acc_t &acc, const fx_agg_t &agg, const draw_t &d,
                     ty_errnum_t &err) {
  if (FX_AGG_COUNT_STAR == agg.kind || FX_AGG_COUNT == agg.kind)
    return std::to_string(acc.count);
  if (0 == acc.count)
    return "null";
  if (FX_AGG_SUM == agg.kind) {
    // Past 20 digits of units, the sum is out of range whatever the ones.
    const type_info_t &t = info_of(TY_EVAL_D128);
    const bool fits = acc.units < 100 * SUM_UNIT && acc.units > -100 * SUM_UNIT;
    const ty_int128_t sum = fits ? acc.units * SUM_UNIT + acc.v.i : 0;
    if (!fits || sum < t.min || sum > t.max)
      err = TY_ERR_RANGE;
    return digits_of(sum);
  }
  return text_of(d.types[agg.col], acc.v);
}

/* Which of a draw's calcs the plan needs: what it gives reads them, or a calc
 * it needs does. */
std::vector<uint8_t> needed_calcs(const draw_t &d) {
  std::vector<uint8_t> need(d.types.size(), 0);
  for (int c : d.keys)
    need[c] = 1;
  for (int c : d.outs)
    need[c] = 1;
  for (const fx_agg_t &a : d.aggs) {
    if (a.col >= 0)
      need[a.col] = 1;
  }
  for (size_t k = d.calcs.size(); k-- > 0;) {
    if (!need[d.nsrc + k])
      continue;
    const auto mark = [&](const expr_t &e, auto &self) -> void {
      if (e.a >= 0)
        need[e.a] = 1;
      if (e.b >= 0)
        need[e.b] = 1;
      for (const expr_t &kid : e.kids)
        self(kid, self);
    };
    mark(d.calcs[k], mark);
  }
  return need;
}

/* What the plan of a draw must give, over batches of size rows.
 * 1. Take the rows a batch at a time: a batch is the unit of an error, as
 *    the filter, and then each calc, runs on all of it.
 * 2. Keep the live rows whose filter is true.
 * 3. Compute each calc that is needed, for the rows kept. The first calc
 *    that fails, at its first row, ends the plan.
 * 4. Give the columns of each row, or add the row to its group.
 * 5. At the end, give the groups. */
outcome_t expect(const draw_t &d, uint32_t size) {
  outcome_t out;
  std::map<std::string, std::vector<acc_t>> groups;
  if (d.outs.empty() && d.keys.empty())
    groups[""].resize(d.aggs.size());
  const std::vector<uint8_t> need = needed_calcs(d);
  const uint32_t n = static_cast<uint32_t>(d.rows.size());
  // 1.
  for (uint32_t from = 0; from < n; from += size) {
    const uint32_t to = std::min(n, from + size);
    // 2.
    std::vector<std::pair<uint32_t, row_t>> kept;
    for (uint32_t r = from; r < to; ++r) {
      if (d.dead[r])
        continue;
      ++out.rows_in;
      value_t pass;
      pass.i = 1;
      if (d.has_filter)
        eval(d.filter, d.rows[r], pass); // a test has nothing that fails
      if (pass.null || 0 == pass.i)
        ++out.removed;
      else
        kept.emplace_back(r - from, d.rows[r]);
    }
    // 3.
    for (size_t k = 0; k < d.calcs.size(); ++k) {
      for (auto &[r, row] : kept) {
        value_t v;
        if (need[d.nsrc + k]) {
          out.err = eval(d.calcs[k], row, v);
          out.err_row = r;
          if (TY_OK != out.err)
            return out;
        }
        row.push_back(v);
      }
    }
    // 4.
    for (const auto &[r, row] : kept) {
      std::string line;
      for (int c : d.outs)
        line += text_of(d.types[c], row[c]) + "|";
      for (int c : d.keys)
        line += text_of(d.types[c], row[c]) + "|";
      if (!d.outs.empty()) {
        out.rows.push_back(line);
        continue;
      }
      std::vector<acc_t> &g = groups[line];
      g.resize(d.aggs.size());
      for (size_t a = 0; a < d.aggs.size(); ++a)
        add_to(g[a], d.aggs[a], d, row);
    }
  }
  // 5.
  out.at_end = true;
  for (const auto &[key, g] : groups) {
    std::string line = key;
    for (size_t a = 0; a < d.aggs.size(); ++a)
      line += acc_text(g[a], d.aggs[a], d, out.err) + "|";
    out.rows.push_back(line);
  }
  out.err_row = 0;
  return out;
}

/* ---- fx ---- */

/* The value i of a result's column. */
value_t value_at(const fx_out_col_t &c, uint32_t i) {
  value_t v;
  v.null = 0 != (c.flags[i] & TY_VEC_NULL);
  switch (c.type) {
  case TY_EVAL_I16:
    v.i = result_at<int16_t>(c, i);
    break;
  case TY_EVAL_I32:
    v.i = result_at<int32_t>(c, i);
    break;
  case TY_EVAL_I64:
  case TY_EVAL_D64:
    v.i = result_at<int64_t>(c, i);
    break;
  case TY_EVAL_F32:
    v.d = result_at<float>(c, i);
    break;
  case TY_EVAL_F64:
    v.d = result_at<double>(c, i);
    break;
  case TY_EVAL_BOOL:
    v.i = result_at<uint8_t>(c, i);
    break;
  case TY_EVAL_D128:
    v.i = result_at<ty_int128_t>(c, i);
    break;
  }
  return v;
}

/* Run a plan over a source, and take its rows as text: what the last call
 * of fx gave. The counts go to st. */
int run(const fx_plan_t &plan, mem_source_t &s, std::vector<std::string> &rows,
        fx_stats_t &st) {
  fx_exec_t *x = nullptr;
  REQUIRE(0 == fx_open(plan, mem_src(s), x));
  fx_result_t r;
  int rc;
  while (0 == (rc = fx_next(x, r))) {
    CHECK(r.n > 0);
    CHECK(r.n <= FX_BATCH_MAX);
    for (uint32_t i = 0; i < r.n; ++i) {
      std::string line;
      for (const fx_out_col_t &c : r.cols)
        line += text_of(c.type, value_at(c, i)) + "|";
      rows.push_back(line);
    }
  }
  fx_exec_stats(x, st);
  fx_close(x); // it keeps the error, if there is one
  return rc;
}

/* A number of the environment, or the value for none. */
uint64_t env_or(const char *name, uint64_t none) {
  const char *s = getenv(name);
  return s != nullptr ? strtoull(s, nullptr, 0) : none;
}

} // namespace

// Verify random pipelines give what a plain loop gives (ISSUE.md 8.5): the
// columns, their forms, nulls, dead rows, the filter, the calcs, the keys,
// the aggregates, the size of a batch and the memory limit all vary.
// 1. For each of 800 draws, make the rows and the plan from the draw's seed,
//    and compile the plan's text.
// 2. Run it over batches of three sizes, and with keys at a random limit
//    each, with a spill.
// 3. Confirm the rows are the loop's, in the source's order if the plan gives
//    columns, and the counts are too; or that the error is the loop's: its
//    code, its row in the batch, and the rows given before it.
// 4. Confirm the source is closed once, and no file is left.
// 5. With the default seed and number of draws, confirm the draws met each
//    case: errors, spills, and rows. Other draws may miss one (ISSUE.md 8.18).
TEST_CASE("random: pipelines against the loop") {
  const uint64_t default_seed = 1, default_draws = 800;
  const uint64_t seed = env_or("FX_PIPE_SEED", default_seed);
  const uint64_t draws = env_or("FX_PIPE_DRAWS", default_draws);
  int failed = 0, sums = 0, spilled = 0, columns = 0, one_row = 0, grouped = 0;
  for (uint64_t k = 0; k < draws; ++k) {
    // 1.
    const draw_t d = make_draw(seed + k);
    INFO("FX_PIPE_DRAWS=1 FX_PIPE_SEED=", seed + k, ", ", d.rows.size(),
         " rows\n", d.text);
    fx_plan_t plan;
    REQUIRE_MESSAGE(0 == fx_plan_compile(d.text.data(), d.text.size(), plan),
                    fx_errmsg());
    rng_t rng{~(seed + k)};
    const uint32_t sizes[] = {1 + rng.below(40), 1 + rng.below(3000),
                              FX_BATCH_MAX};
    for (uint32_t size : sizes) {
      // A batch of a row or two, of thousands of rows, tests nothing more.
      if (d.rows.size() / size > 2000)
        continue;
      // 2.
      const uint64_t limits[] = {2000, 20000, 200000, 256ull << 20};
      fake_spill_t fake;
      plan.memory_limit = limits[rng.below(4)];
      plan.spill = spill_of(fake);
      INFO("batches of ", size, ", limit ", plan.memory_limit);
      mem_source_t s = make_source(d, size, rng);
      outcome_t want = expect(d, size);
      std::vector<std::string> got;
      fx_stats_t st;
      const int rc = run(plan, s, got, st);

      // 3.
      if (TY_OK != want.err) {
        ++(want.at_end ? sums : failed);
        REQUIRE(-1 == rc);
        CHECK(FX_ERR_EVAL == fx_errnum());
        CHECK(want.err == fx_errty());
        CHECK(want.err_row == fx_eval_row());
        if (!d.outs.empty())
          CHECK(want.rows == got);
      } else {
        INFO("error: ", std::string(fx_errmsg()));
        REQUIRE(1 == rc);
        if (d.outs.empty()) {
          std::sort(want.rows.begin(), want.rows.end());
          std::sort(got.begin(), got.end());
        }
        // Not a CHECK of the two lists: a failure would print them whole.
        const bool same = want.rows == got;
        CHECK(same);
        CHECK(want.rows_in == st.rows_in);
        CHECK(want.removed == st.rows_removed);
        CHECK(want.rows.size() == st.rows_out);
        spilled += st.spill_depth > 0;
        ++(!d.outs.empty() ? columns : d.keys.empty() ? one_row : grouped);
      }
      // 4.
      CHECK(1 == s.closed);
      CHECK(0 == fake.live());
    }
  }
  MESSAGE("runs: ", columns, " of columns, ", one_row, " of one row, ", grouped,
          " of groups, ", spilled, " spilled, ", failed, " failed in a calc, ",
          sums, " in a sum");
  // 5.
  if (default_seed == seed && default_draws == draws) {
    CHECK(columns > 50);
    CHECK(one_row > 50);
    CHECK(grouped > 100);
    CHECK(spilled > 20);
    CHECK(failed > 20);
    CHECK(sums > 5);
  }
}
