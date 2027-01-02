/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_text.cc -- the text of a plan (FX_DESIGN.md section 7): a reader of
 * forms in Janet's syntax, and the compiler of one plan form into an
 * fx_plan_t, or of a tree of them into an fx_tree_t. An expression, of the
 * filter or of a calc, is ty's to read: its text is cut out, given the
 * parameters of the columns it reads, and compiled by ty, whose error is moved
 * to its place in the plan's text.
 */
#include <ctype.h>
#include <new>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "fx.h"
#include "fx_internal.h"

namespace {

/* The deepest nesting of forms: a bound for hostile text. */
constexpr int MAX_DEPTH = 64;

/* A form read from the text: an atom, or a list in () or []. */
struct node_t {
  enum kind_t { ATOM, PAREN, BRACKET } kind = ATOM;
  std::string atom;
  std::vector<node_t> kids;
  uint32_t line = 1;
  uint32_t col = 1;
};

/* Record "line:col: why" as an invalid plan, and return -1. */
int fail_at(const node_t &at, const char *why) {
  char msg[200];
  snprintf(msg, sizeof(msg), "%u:%u: %s", at.line, at.col, why);
  return fx_set_error(FX_ERR_INVALID, msg);
}

/* Say fx's error, one of the whole of the form n, at its place; return -1. */
int fail_here(const node_t &n) {
  if (FX_ERR_NOMEM == fx_errnum())
    return -1;
  char msg[200];
  snprintf(msg, sizeof(msg), "%u:%u: %s", n.line, n.col, fx_errmsg());
  return fx_set_error(fx_errnum(), msg);
}

/* The reader: a position in the text, and where it is in lines. */
struct reader_t {
  const char *text;
  size_t len;
  size_t pos = 0;
  uint32_t line = 1;
  uint32_t col = 1;

  /* The next byte, or 0 at the end. */
  char peek() const { return pos < len ? text[pos] : '\0'; }

  /* Step over one byte. */
  void advance() {
    if ('\n' == text[pos]) {
      ++line;
      col = 1;
    } else {
      ++col;
    }
    ++pos;
  }

  /* Step over blanks and comments, which run from ';' to the line's end. */
  void skip() {
    while (pos < len) {
      const char c = text[pos];
      if (' ' == c || '\t' == c || '\n' == c || '\r' == c) {
        advance();
      } else if (';' == c) {
        while (pos < len && '\n' != text[pos])
          advance();
      } else {
        break;
      }
    }
  }

  /* Whether c ends an atom. */
  static bool delimiter(char c) { return strchr(" \t\n\r;()[]", c) != nullptr; }

  /* Read one form into n: 0, or -1 with the error set. */
  int read(node_t &n, int depth) {
    skip();
    n.line = line;
    n.col = col;
    if (pos >= len)
      return fail_at(n, "the text ends where a form should be");
    if (depth > MAX_DEPTH)
      return fail_at(n, "forms nest too deep");
    const char c = text[pos];
    // A NUL ends an atom (delimiter() uses strchr), so a form that starts at
    // one would read no byte, and a list would never end.
    if ('\0' == c)
      return fail_at(n, "a NUL byte in the text");
    if (')' == c || ']' == c)
      return fail_at(n, "a closing bracket with no opening one");
    if ('(' == c || '[' == c) {
      n.kind = '(' == c ? node_t::PAREN : node_t::BRACKET;
      const char close = '(' == c ? ')' : ']';
      advance();
      for (;;) {
        skip();
        if (pos >= len)
          return fail_at(n, "a bracket that is never closed");
        if (')' == text[pos] || ']' == text[pos]) {
          if (close != text[pos])
            return fail_at(n, "brackets of two kinds do not match");
          advance();
          return 0;
        }
        node_t kid;
        if (0 != read(kid, depth + 1))
          return -1;
        n.kids.push_back(std::move(kid));
      }
    }
    n.kind = node_t::ATOM;
    while (pos < len && !delimiter(text[pos])) {
      n.atom.push_back(text[pos]);
      advance();
    }
    return 0;
  }
};

/* Where the form at a byte of a program's text was in the plan's text. */
struct place_t {
  size_t at;  /* the form's first byte, in the program */
  size_t len; /* an atom's bytes, which are the same in both; 1 of a list */
  uint32_t line, col;
};

/* Write a form as text, with one blank between forms, and note the place of
 * each form in it. */
void emit(const node_t &n, std::string &out, std::vector<place_t> &places) {
  places.push_back(
      {out.size(), node_t::ATOM == n.kind ? n.atom.size() : 1, n.line, n.col});
  if (node_t::ATOM == n.kind) {
    out += n.atom;
    return;
  }
  out += node_t::PAREN == n.kind ? '(' : '[';
  for (size_t i = 0; i < n.kids.size(); ++i) {
    if (i)
      out += ' ';
    emit(n.kids[i], out, places);
  }
  out += node_t::PAREN == n.kind ? ')' : ']';
}

/*
 * Record ty's error on a program as one of the plan's text, and return -1.
 * 1. Split ty's "line:col: why". A program is one line, so col is its byte.
 * 2. Find the last form that starts at that byte or before it: the whole
 *    expression, if the byte is before them all.
 * 3. Say why at that form's place, and as far into an atom as ty said.
 */
int fail_in_program(const std::vector<place_t> &places) {
  if (TY_ERR_NOMEM == ty_errnum())
    return fx_set_error(FX_ERR_NOMEM, "out of memory");

  // 1.
  const char *why = ty_errmsg();
  unsigned line = 1, col = 1;
  int head = 0;
  if (2 == sscanf(why, "%u:%u: %n", &line, &col, &head))
    why += head;
  const size_t byte = col > 0 ? col - 1 : 0;

  // 2.
  const place_t *at = &places[0];
  for (const place_t &p : places) {
    if (p.at > byte)
      break;
    at = &p;
  }

  // 3.
  node_t n;
  n.line = at->line;
  n.col = at->col;
  if (byte >= at->at && byte - at->at < at->len)
    n.col += static_cast<uint32_t>(byte - at->at);
  return fail_at(n, why);
}

/* Whether n is an atom with this text. */
bool is_atom(const node_t &n, const char *text) {
  return node_t::ATOM == n.kind && n.atom == text;
}

/* The type a name says: "i16", "i32", "i64", "f32", "f64", "bool", "d64" or
 * "d128". */
bool type_of(const std::string &name, fx_type_t &out) {
  static const struct {
    const char *name;
    fx_type_t type;
  } types[] = {{"i16", TY_EVAL_I16}, {"i32", TY_EVAL_I32},
               {"i64", TY_EVAL_I64}, {"f32", TY_EVAL_F32},
               {"f64", TY_EVAL_F64}, {"bool", TY_EVAL_BOOL},
               {"d64", TY_EVAL_D64}, {"d128", TY_EVAL_D128}};
  for (const auto &t : types) {
    if (name == t.name) {
      out = t.type;
      return true;
    }
  }
  return false;
}

/* The name a type is written with in a program's parameter. */
const char *type_name(fx_type_t type) {
  switch (type) {
  case TY_EVAL_I16:
    return "i16";
  case TY_EVAL_I32:
    return "i32";
  case TY_EVAL_I64:
    return "i64";
  case TY_EVAL_F32:
    return "f32";
  case TY_EVAL_F64:
    return "f64";
  case TY_EVAL_BOOL:
    return "bool";
  case TY_EVAL_D64:
    return "d64";
  case TY_EVAL_D128:
    return "d128";
  }
  return "";
}

/* The plan's column names and their types, as the text declared. */
struct columns_t {
  std::vector<std::string> names;
  std::vector<fx_type_t> types;

  /* The index of a column of this name, or -1. */
  int find(const std::string &name) const {
    for (size_t i = 0; i < names.size(); ++i) {
      if (names[i] == name)
        return static_cast<int>(i);
    }
    return -1;
  }
};

/* Whether a column name is one: a letter or '_', then letters, digits and
 * '_'; and not a word of ty's language. */
bool name_ok(const std::string &s) {
  static const char *const reserved[] = {"fn", "let", "nil", "true", "false"};
  if (s.empty() || !(isalpha(static_cast<unsigned char>(s[0])) || '_' == s[0]))
    return false;
  for (char c : s) {
    if (!(isalnum(static_cast<unsigned char>(c)) || '_' == c))
      return false;
  }
  for (const char *r : reserved) {
    if (s == r)
      return false;
  }
  return true;
}

/* Read "[name:type ...]" into cols. */
int read_columns(const node_t &n, columns_t &cols) {
  if (node_t::BRACKET != n.kind)
    return fail_at(n, "the columns come in [ ]: [name:type ...]");
  for (const node_t &k : n.kids) {
    const size_t colon = k.atom.find(':');
    if (node_t::ATOM != k.kind || std::string::npos == colon)
      return fail_at(k, "a column is name:type");
    const std::string name = k.atom.substr(0, colon);
    fx_type_t type;
    if (!name_ok(name))
      return fail_at(k, "a column's name is not valid");
    if (!type_of(k.atom.substr(colon + 1), type))
      return fail_at(
          k, "a column's type is i16, i32, i64, f32, f64, bool, d64 or d128");
    if (cols.find(name) >= 0)
      return fail_at(k, "two columns have one name");
    cols.names.push_back(name);
    cols.types.push_back(type);
  }
  return 0;
}

/* Note in used each column the form reads. */
void mark_used(const node_t &n, const columns_t &cols,
               std::vector<uint8_t> &used) {
  if (node_t::ATOM == n.kind) {
    const int c = cols.find(n.atom);
    if (c >= 0)
      used[c] = 1;
    return;
  }
  for (const node_t &k : n.kids)
    mark_used(k, cols, used);
}

/*
 * Make the program of the expression e: its text, the columns it reads, and
 * the type ty gives it. Returns 0, or -1 with the error at its place in the
 * plan's text.
 * 1. Find the columns that e names: each is a parameter, a vector.
 * 2. Write "(fn [x:i32.v ...] e)", with the parameters in the columns' order.
 * 3. Compile it, for its type and its errors.
 */
int make_program(const node_t &e, const columns_t &cols, std::string &program,
                 std::vector<int32_t> &reads, ty_eval_slot_t &type) {
  // 1.
  std::vector<uint8_t> used(cols.names.size(), 0);
  mark_used(e, cols, used);

  // 2.
  std::string text = "(fn [";
  for (size_t c = 0; c < used.size(); ++c) {
    if (!used[c])
      continue;
    if (!reads.empty())
      text += ' ';
    text += cols.names[c] + ":" + type_name(cols.types[c]) + ".v";
    reads.push_back(static_cast<int32_t>(c));
  }
  text += "] ";
  std::vector<place_t> places;
  emit(e, text, places);
  text += ')';

  // 3.
  ty_prog_t *prog = nullptr;
  if (0 != ty_prog_compile(text.data(), text.size(), &prog))
    return fail_in_program(places);
  type = ty_prog_result(prog);
  ty_prog_free(prog);
  program = std::move(text);
  return 0;
}

/* Make the filter of "(filter E)". cols are the source's alone: the filter
 * runs before the calcs, so a calc's name is not one it knows. */
int read_filter(const node_t &n, const columns_t &cols, fx_plan_t &plan) {
  if (2 != n.kids.size())
    return fail_at(n, "a filter is (filter expression)");
  ty_eval_slot_t type;
  if (0 != make_program(n.kids[1], cols, plan.filter, plan.filter_cols, type))
    return -1;
  if (plan.filter_cols.empty())
    return fail_at(n, "the filter reads no column");
  if (!type.vec || TY_EVAL_BOOL != type.type)
    return fail_at(n.kids[1], "the filter is not a bool vector");
  return 0;
}

/* Make a calc: "(calc name expression)". Its program takes the columns the
 * expression reads, the source's and earlier calcs', or none: a constant, the
 * same in each row. The calc is a column after those, of the type its program
 * gives. */
int read_calc(const node_t &n, columns_t &cols, fx_plan_t &plan) {
  if (3 != n.kids.size() || node_t::ATOM != n.kids[1].kind)
    return fail_at(n, "a calc is (calc name expression)");
  if (!name_ok(n.kids[1].atom))
    return fail_at(n.kids[1], "a calc's name is not valid");
  if (cols.find(n.kids[1].atom) >= 0)
    return fail_at(n.kids[1], "two columns have one name");
  fx_calc_t calc;
  ty_eval_slot_t type;
  if (0 != make_program(n.kids[2], cols, calc.program, calc.cols, type))
    return -1;
  if (!type.vec)
    return fail_at(n.kids[2], "a calc is a vector");
  cols.names.push_back(n.kids[1].atom);
  cols.types.push_back(type.type);
  plan.calcs.push_back(std::move(calc));
  return 0;
}

/* The column an atom names, or -1 with the error set. */
int read_column_ref(const node_t &n, const columns_t &cols, int32_t &out) {
  const int c = node_t::ATOM == n.kind ? cols.find(n.atom) : -1;
  if (c < 0)
    return fail_at(n, "not a column of the plan");
  out = c;
  return 0;
}

/* Read the aggregates of n from kid first on: "(count)", "(count c)",
 * "(sum c)", "(min c)" and "(max c)", or "(as name A)" of one of them. names
 * gets the name of each, or "". */
int read_aggs(const node_t &n, size_t first, const columns_t &cols,
              fx_plan_t &plan, std::vector<std::string> &names) {
  for (size_t i = first; i < n.kids.size(); ++i) {
    const node_t &item = n.kids[i];
    const bool named = node_t::PAREN == item.kind && !item.kids.empty() &&
                       is_atom(item.kids[0], "as");
    if (named && (3 != item.kids.size() || !name_ok(item.kids[1].atom)))
      return fail_at(item, "a named aggregate is (as name aggregate)");
    names.push_back(named ? item.kids[1].atom : "");
    const node_t &a = named ? item.kids[2] : item;
    if (node_t::PAREN != a.kind || a.kids.empty() ||
        node_t::ATOM != a.kids[0].kind)
      return fail_at(a, "an aggregate is (count), (count c), (sum c), "
                        "(min c) or (max c)");
    fx_agg_t agg;
    const std::string &op = a.kids[0].atom;
    if ("count" == op && 1 == a.kids.size()) {
      agg.kind = FX_AGG_COUNT_STAR;
    } else {
      if ("count" == op)
        agg.kind = FX_AGG_COUNT;
      else if ("sum" == op)
        agg.kind = FX_AGG_SUM;
      else if ("min" == op)
        agg.kind = FX_AGG_MIN;
      else if ("max" == op)
        agg.kind = FX_AGG_MAX;
      else
        return fail_at(a.kids[0], "an aggregate is count, sum, min or max");
      if (2 != a.kids.size())
        return fail_at(a, "this aggregate takes one column");
      if (0 != read_column_ref(a.kids[1], cols, agg.col))
        return -1;
    }
    plan.aggs.push_back(agg);
  }
  return 0;
}

/* Read "(agg A ...)". */
int read_agg_clause(const node_t &n, const columns_t &cols, fx_plan_t &plan,
                    std::vector<std::string> &names) {
  if (n.kids.size() < 2)
    return fail_at(n, "an agg has at least one aggregate");
  return read_aggs(n, 1, cols, plan, names);
}

/* Read "(group [k ...] A ...)": the keys, then the aggregates, if any. */
int read_group(const node_t &n, const columns_t &cols, fx_plan_t &plan,
               std::vector<std::string> &names) {
  if (n.kids.size() < 2 || node_t::BRACKET != n.kids[1].kind ||
      n.kids[1].kids.empty())
    return fail_at(n, "a group is (group [key ...] aggregate ...)");
  for (const node_t &k : n.kids[1].kids) {
    int32_t c;
    if (0 != read_column_ref(k, cols, c))
      return -1;
    plan.group_cols.push_back(c);
    names.push_back(k.atom);
  }
  return read_aggs(n, 2, cols, plan, names);
}

/* Read "(out c ...)". */
int read_out(const node_t &n, const columns_t &cols, fx_plan_t &plan,
             std::vector<std::string> &names) {
  if (n.kids.size() < 2)
    return fail_at(n, "an out has at least one column");
  for (size_t i = 1; i < n.kids.size(); ++i) {
    int32_t c;
    if (0 != read_column_ref(n.kids[i], cols, c))
      return -1;
    plan.out_cols.push_back(c);
    names.push_back(n.kids[i].atom);
  }
  return 0;
}

/* Check that root is "(plan INPUT clause ...)". */
int check_plan_form(const node_t &root) {
  if (node_t::PAREN != root.kind || root.kids.size() < 3 ||
      !is_atom(root.kids[0], "plan"))
    return fail_at(root, "a plan is (plan [columns] clause ...)");
  return 0;
}

/* Build the plan of the clauses of a plan form, over the columns source. names
 * gets the name of each column of its results, "" for an aggregate that has
 * none. The caller checks the plan's shape. */
int read_clauses(const node_t &root, const columns_t &source, fx_plan_t &plan,
                 std::vector<std::string> &names) {
  plan.columns = source.types;
  columns_t cols = source; /* cols grows by the calcs */
  bool have_filter = false, have_end = false;
  for (size_t i = 2; i < root.kids.size(); ++i) {
    const node_t &clause = root.kids[i];
    if (node_t::PAREN != clause.kind || clause.kids.empty())
      return fail_at(
          clause,
          "a clause is (calc ...), (filter ...), (agg ...), (group ...) or "
          "(out ...)");
    if (have_end)
      return fail_at(clause, "nothing follows agg, group or out");
    if (is_atom(clause.kids[0], "calc")) {
      if (0 != read_calc(clause, cols, plan))
        return -1;
    } else if (is_atom(clause.kids[0], "filter")) {
      if (have_filter)
        return fail_at(clause, "a plan has one filter");
      have_filter = true;
      if (0 != read_filter(clause, source, plan))
        return -1;
    } else if (is_atom(clause.kids[0], "agg")) {
      have_end = true;
      if (0 != read_agg_clause(clause, cols, plan, names))
        return -1;
    } else if (is_atom(clause.kids[0], "group")) {
      have_end = true;
      if (0 != read_group(clause, cols, plan, names))
        return -1;
    } else if (is_atom(clause.kids[0], "out")) {
      have_end = true;
      if (0 != read_out(clause, cols, plan, names))
        return -1;
    } else {
      return fail_at(clause.kids[0],
                     "a clause is calc, filter, agg, group or out");
    }
  }
  if (!have_end)
    return fail_at(root,
                   "a plan ends with (agg ...), (group ...) or (out ...)");
  return 0;
}

int read_input(const node_t &n, fx_tree_t &tree, columns_t &cols);

/* Build the node of a plan form, with what it reads. */
int read_plan(const node_t &n, fx_tree_t &tree,
              std::vector<std::string> &names) {
  if (0 != check_plan_form(n))
    return -1;
  tree.kind = FX_TREE_PLAN;
  tree.kids.resize(1);
  columns_t source;
  if (0 != read_input(n.kids[1], tree.kids[0], source) ||
      0 != read_clauses(n, source, tree.plan, names))
    return -1;
  return 0 != fx_plan_check(tree.plan) ? fail_here(n) : 0;
}

/* The kind of a join that a word says. */
bool join_kind_of(const node_t &n, fx_join_kind_t &out) {
  static const char *const words[] = {"inner", "left", "right",
                                      "full",  "semi", "anti"};
  for (int i = FX_JOIN_INNER; i <= FX_JOIN_ANTI; ++i) {
    if (is_atom(n, words[i])) {
      out = static_cast<fx_join_kind_t>(i);
      return true;
    }
  }
  return false;
}

/*
 * Build the node of "(join kind [[p b] ...] probe build)", with its sides,
 * and give its columns.
 * 1. Read the two sides, for their columns.
 * 2. Read the keys: of each pair, a column of the probe side and one of the
 *    build side.
 * 3. Check the join, and give the probe side's columns, then the build side's
 *    if the join has them.
 */
int read_join(const node_t &n, fx_tree_t &tree, columns_t &cols) {
  fx_join_plan_t &join = tree.join;
  if (5 != n.kids.size() || node_t::BRACKET != n.kids[2].kind)
    return fail_at(n, "a join is (join kind [[probe-key build-key] ...] "
                      "probe build)");
  if (!join_kind_of(n.kids[1], join.kind))
    return fail_at(n.kids[1],
                   "a join is inner, left, right, full, semi or anti");

  // 1.
  tree.kind = FX_TREE_JOIN;
  tree.kids.resize(2);
  columns_t probe, build;
  if (0 != read_input(n.kids[3], tree.kids[0], probe) ||
      0 != read_input(n.kids[4], tree.kids[1], build))
    return -1;
  join.probe_columns = probe.types;
  join.build_columns = build.types;

  // 2.
  for (const node_t &k : n.kids[2].kids) {
    if (node_t::BRACKET != k.kind || 2 != k.kids.size())
      return fail_at(k, "a join's key is [probe-column build-column]");
    const int p = probe.find(k.kids[0].atom), b = build.find(k.kids[1].atom);
    if (p < 0)
      return fail_at(k.kids[0], "not a column of the probe side");
    if (b < 0)
      return fail_at(k.kids[1], "not a column of the build side");
    join.probe_keys.push_back(p);
    join.build_keys.push_back(b);
  }

  // 3.
  if (0 != fx_join_result_types(join, cols.types))
    return fail_here(n);
  cols.names = probe.names;
  if (cols.types.size() > cols.names.size()) {
    for (const std::string &name : build.names) {
      if (probe.find(name) >= 0)
        return fail_at(n, "two columns of a join have one name");
      cols.names.push_back(name);
    }
  }
  return 0;
}

/* Build what a plan or a join reads: the columns of a source, a plan, or a
 * join. cols gets its columns, whose names are all different. */
int read_input(const node_t &n, fx_tree_t &tree, columns_t &cols) {
  if (node_t::BRACKET == n.kind) {
    if (0 != read_columns(n, cols))
      return -1;
    tree.columns = cols.types;
    return 0;
  }
  if (!n.kids.empty() && is_atom(n.kids[0], "join"))
    return read_join(n, tree, cols);
  if (n.kids.empty() || !is_atom(n.kids[0], "plan"))
    return fail_at(n, "an input is [name:type ...], (plan ...) or (join ...)");
  std::vector<std::string> names;
  if (0 != read_plan(n, tree, names))
    return -1;
  for (const std::string &name : names) {
    if (name.empty())
      return fail_at(n, "an aggregate of an inner plan has a name: "
                        "(as name aggregate)");
    if (cols.find(name) >= 0)
      return fail_at(n, "two columns of an inner plan have one name");
    cols.names.push_back(name);
  }
  return fx_result_types(tree.plan, cols.types);
}

/* Read the one form of a text. */
int read_text(const char *text, size_t len, node_t &root) {
  reader_t rd{text, len};
  if (0 != rd.read(root, 0))
    return -1;
  rd.skip();
  if (rd.pos < rd.len) {
    node_t at;
    at.line = rd.line;
    at.col = rd.col;
    return fail_at(at, "text after the plan form");
  }
  return 0;
}

} // namespace

/* Compile a plan's text into a plan. */
int fx_plan_compile(const char *text, size_t len, fx_plan_t &out) {
  try {
    node_t root;
    columns_t source;
    std::vector<std::string> names;
    fx_plan_t plan;
    if (0 != read_text(text, len, root) || 0 != check_plan_form(root) ||
        0 != read_columns(root.kids[1], source) ||
        0 != read_clauses(root, source, plan, names) ||
        0 != fx_plan_check(plan))
      return -1;
    out = std::move(plan);
    return 0;
  } catch (const std::bad_alloc &) {
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  } catch (...) {
    return fx_set_error(FX_ERR_INTERNAL, "an exception inside fx");
  }
}

/* Compile a tree's text into a tree. */
int fx_tree_compile(const char *text, size_t len, fx_tree_t &out) {
  try {
    node_t root;
    std::vector<std::string> names;
    fx_tree_t tree;
    if (0 != read_text(text, len, root) || 0 != read_plan(root, tree, names))
      return -1;
    out = std::move(tree);
    return 0;
  } catch (const std::bad_alloc &) {
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  } catch (...) {
    return fx_set_error(FX_ERR_INTERNAL, "an exception inside fx");
  }
}
