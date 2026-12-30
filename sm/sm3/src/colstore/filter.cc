/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * filter.cc -- a filter of a column store table (sm3.h,
 * ../../COLSTORE.md §12.2): a program of ty's evaluation engine, run on
 * each row group's columns as vectors, with its zonemap pruning first.
 * It gives each batch of rows a byte for each row, 1 where the program
 * is true. What the caller does with the bytes, such as to count them,
 * is the caller's.
 */

#include "colstore.h"

#include "ty_eval.h"
#include "ty_float.h"
#include "ty_vec.h"

#include <stdint.h>

#include <algorithm>
#include <cstring>

namespace sm3 {

/*
 * A predicate of a column ty has a type of, as a delta row is tested: a
 * comparison of the value with constants, with no program run on one row.
 */
struct delta_pred_t {
  int32_t att = 0;
  ty_eval_type_t type = TY_EVAL_I32;
  col_op_t op = col_op_t::eq;
  uint64_t value = 0;       /* the constant, as the program's slot */
  std::vector<uint64_t> in; /* an IN list's */
};

/* The state of a filter: its program, its scans and its buffers. */
struct col_filter_t {
  table_t *table = nullptr;
  ty_prog_t *prog = nullptr;
  ty_run_t *run = nullptr;
  ty_prog_t *code_prog = nullptr; /* a run of codes; keyed's */
  ty_run_t *code_run = nullptr;
  std::vector<col_bound_t> keyed; /* tested on a dictionary's codes */
  std::vector<uint8_t> keyed_flags, keyed_match;
  std::vector<int32_t> attnums;      /* the program's vector parameters */
  std::vector<uint64_t> sslots;      /* its scalar parameters, after them */
  std::vector<ty_eval_type_t> types; /* of each parameter */
  uint64_t first = 0, last = UINT64_MAX;
  col_scan_t *scan = nullptr; /* the row groups */
  bool shared = false;        /* scan is a row cursor's, which closes it */
  bool codes_only = false;    /* a keyed bound is tested on codes alone */
  scan_t *delta = nullptr;    /* the delta store; after the row groups */
  bool delta_done = false;    /* the row groups are done */
  bool delta_end = false;     /* the delta store is done */
  std::vector<std::vector<uint8_t>> values; /* a parameter's, if expanded */
  std::vector<std::vector<uint8_t>> flags;  /* a parameter's, if changed */
  std::vector<uint8_t> invalid;             /* a row's TY_VEC_NOTVALID */
  std::vector<uint8_t> id_bytes;            /* the _ids, if expanded */
  std::vector<uint64_t> id_list;            /* a delta batch's _ids */
  std::vector<uint8_t> match;
  /* A delta row's, made once: its datums, and the program's arguments. */
  std::vector<sm2::datum_t> row_d;
  std::unique_ptr<bool[]> row_null;
  std::vector<uint64_t> row_slot;
  std::vector<uint8_t> row_flag;
  std::vector<ty_arg_t> row_args;
  /*
   * With direct, a delta row's numeric predicates are these, tested
   * on the datums: a program on one row costs more than the row's
   * deform. row_n is the columns it reads: the last any test needs.
   */
  bool direct = false;
  std::vector<delta_pred_t> dpreds;
  size_t row_n = 0;
};

namespace {

/*
 * A dictionary's codes are uint16_t, and the program reads them as i16:
 * a code is below the rows of a CG, and the end of a run of codes, which
 * the program also takes, is at most the rows.
 */
static_assert(TY_CHUNK_READ_MAX <= INT16_MAX, "a code is read as an i16");

/* The test of a run of codes: lo <= code < hi. */
constexpr std::string_view code_program =
    "(fn [c:i16.v lo:i16 hi:i16] (and.bool.v "
    "(cmp.ge.i16.v c (splat.i16 lo)) (cmp.lt.i16.v c (splat.i16 hi))))";

/* Record ty's error as sm's; returns -1. */
int ty_failed() {
  sm1::errnum_t code;
  switch (ty_errnum()) {
  case TY_ERR_NOMEM:
    code = sm1::SM_ERR_NOMEM;
    break;
  case TY_ERR_EXCEPTION:
    code = sm1::SM_ERR_EXCEPTION;
    break;
  default:
    code = sm1::SM_ERR_INVALID;
    break;
  }
  return sm1::seterr(code, ty_errmsg());
}

/* Fail with SM_ERR_INVALID: what is wrong with a filter. */
int invalid(const std::string &what) {
  return sm1::seterr(sm1::SM_ERR_INVALID, "filter: " + what);
}

/* The bytes of a value of type t. */
uint32_t eval_size(ty_eval_type_t t) {
  static const uint8_t size[] = {2, 4, 8, 4, 8, 1, 8, 16};
  return size[int(t)];
}

/* The program's type of column type t, into out; false if it has none. */
bool eval_type_of(const sm2::type_t *t, ty_eval_type_t &out) {
  if (&sm2::type_int2 == t) {
    out = TY_EVAL_I16;
  } else if (&sm2::type_int4 == t) {
    out = TY_EVAL_I32;
  } else if (&sm2::type_int8 == t) {
    out = TY_EVAL_I64;
  } else if (&sm2::type_float4 == t) {
    out = TY_EVAL_F32;
  } else if (&sm2::type_float8 == t) {
    out = TY_EVAL_F64;
  } else if (&sm2::type_bool == t) {
    out = TY_EVAL_BOOL;
  } else {
    return false;
  }
  return true;
}

/* Write datum d, of program type t, into the 8 bytes at slot. */
void datum_to_slot(ty_eval_type_t t, sm2::datum_t d, uint64_t &slot) {
  slot = 0;
  switch (t) {
  case TY_EVAL_I16: {
    int16_t v = sm2::datum_to_int16(d);
    memcpy(&slot, &v, sizeof v);
    break;
  }
  case TY_EVAL_I32: {
    int32_t v = sm2::datum_to_int32(d);
    memcpy(&slot, &v, sizeof v);
    break;
  }
  case TY_EVAL_I64: {
    int64_t v = sm2::datum_to_int64(d);
    memcpy(&slot, &v, sizeof v);
    break;
  }
  case TY_EVAL_F32: {
    float v = sm2::datum_to_float(d);
    memcpy(&slot, &v, sizeof v);
    break;
  }
  case TY_EVAL_F64: {
    double v = sm2::datum_to_double(d);
    memcpy(&slot, &v, sizeof v);
    break;
  }
  case TY_EVAL_BOOL: {
    uint8_t v = sm2::datum_to_bool(d) ? 1 : 0;
    memcpy(&slot, &v, sizeof v);
    break;
  }
  case TY_EVAL_D64:
  case TY_EVAL_D128:
    break; // no column has these program types here (eval_type_of)
  }
}

/*
 * Compare the values of type t in slots a and b: -1, 0 or 1, as ty's
 * comparisons do, a NaN above every number and equal to itself.
 */
int slot_cmp(ty_eval_type_t t, uint64_t a, uint64_t b) {
  switch (t) {
  case TY_EVAL_I16: {
    int16_t x, y;
    memcpy(&x, &a, sizeof x);
    memcpy(&y, &b, sizeof y);
    return (x > y) - (x < y);
  }
  case TY_EVAL_I32: {
    int32_t x, y;
    memcpy(&x, &a, sizeof x);
    memcpy(&y, &b, sizeof y);
    return (x > y) - (x < y);
  }
  case TY_EVAL_I64: {
    int64_t x, y;
    memcpy(&x, &a, sizeof x);
    memcpy(&y, &b, sizeof y);
    return (x > y) - (x < y);
  }
  case TY_EVAL_F32: {
    float x, y;
    memcpy(&x, &a, sizeof x);
    memcpy(&y, &b, sizeof y);
    return ty_fp32_cmp(x, y);
  }
  case TY_EVAL_F64: {
    double x, y;
    memcpy(&x, &a, sizeof x);
    memcpy(&y, &b, sizeof y);
    return ty_fp64_cmp(x, y);
  }
  case TY_EVAL_BOOL:
  default: {
    const uint8_t x = static_cast<uint8_t>(a), y = static_cast<uint8_t>(b);
    return (x > y) - (x < y);
  }
  }
}

/* Whether a value, or a null, meets the predicate p. */
bool dpred_meets(const delta_pred_t &p, bool isnull, uint64_t slot) {
  if (col_op_t::is_null == p.op) {
    return isnull;
  }
  if (isnull) {
    return false; // a comparison with a null is false
  }
  switch (p.op) {
  case col_op_t::eq:
    return 0 == slot_cmp(p.type, slot, p.value);
  case col_op_t::ne:
    return 0 != slot_cmp(p.type, slot, p.value);
  case col_op_t::lt:
    return slot_cmp(p.type, slot, p.value) < 0;
  case col_op_t::le:
    return slot_cmp(p.type, slot, p.value) <= 0;
  case col_op_t::gt:
    return slot_cmp(p.type, slot, p.value) > 0;
  case col_op_t::ge:
    return slot_cmp(p.type, slot, p.value) >= 0;
  case col_op_t::in:
    for (uint64_t v : p.in) {
      if (0 == slot_cmp(p.type, slot, v)) {
        return true;
      }
    }
    return false;
  case col_op_t::not_null:
  default:
    return true;
  }
}

/*
 * The values of a CG's vector as one flat array of its n rows of len
 * bytes: its own array, or a dictionary's values taken by its codes,
 * into buf.
 */
const void *flat_values(const sm2::cg_vec_t &v, uint32_t len,
                        std::vector<uint8_t> &buf) {
  if (nullptr == v.codes) {
    return v.values;
  }
  buf.resize(size_t(v.n) * len);
  const uint8_t *dict = static_cast<const uint8_t *>(v.values);
  for (uint32_t i = 0; i < v.n; i++) {
    memcpy(buf.data() + size_t(i) * len, dict + size_t(v.codes[i]) * len, len);
  }
  return buf.data();
}

/*
 * Run f's program on n rows of args, and set out[0..n): 1 where the
 * result is true, and the row is valid and not null. f->invalid, if not
 * empty, has a TY_VEC_NOTVALID for each row not to be computed.
 * Returns 0 or -1.
 */
int run_batch(col_filter_t *f, uint32_t n, const ty_arg_t *args, uint8_t *out) {
  ty_result_t res;
  // A program of no columns cannot see which rows are excluded, and it
  // could fail on a row that is not read: with none left, it is not run.
  if (!f->invalid.empty() &&
      std::all_of(f->invalid.begin(), f->invalid.begin() + n,
                  [](uint8_t b) { return 0 != b; })) {
    memset(out, 0, n);
    return 0;
  }
  // The program is run on every valid row, and raises the lowest
  // failed one, as PostgreSQL does row by row.
  if (ty_run(f->run, n, args, &res) != 0) {
    return ty_failed();
  }
  const uint8_t *val = static_cast<const uint8_t *>(res.values);
  for (uint32_t i = 0; i < n; i++) {
    bool skip = res.flags && (res.flags[i] & TY_VEC_SKIP);
    skip |= !f->invalid.empty() && f->invalid[i];
    out[i] = (!skip && 0 != val[i]) ? 1 : 0;
  }
  return 0;
}

/*
 * Whether a value with key k meets keyed bound kb: its range, its set,
 * or, for kb.negate, that it is not the key of the set's one value.
 */
bool key_meets(const col_bound_t &kb, const std::string &k) {
  const sm2::cg_bound_t &b = kb.bound;
  if (b.has_lo) {
    const int c = k.compare(b.lo);
    if (c < 0 || (0 == c && !b.lo_incl)) {
      return false;
    }
  }
  if (b.has_hi) {
    const int c = k.compare(b.hi);
    if (c > 0 || (0 == c && !b.hi_incl)) {
      return false;
    }
  }
  if (b.has_in) {
    const bool hit = std::find(b.in.begin(), b.in.end(), k) != b.in.end();
    if (hit == kb.negate) {
      return false;
    }
  }
  return true;
}

/*
 * Whether a value of a column of cd meets keyed bound kb, by its key, into
 * meets: whole is its datum, a varlena with its header, or null. A long
 * value kept in the annex has no key at hand: it meets, and exact is false.
 * Returns 0 or -1.
 */
int value_meets(const column_def_t &cd, const col_bound_t &kb, bool isnull,
                std::string_view whole, bool &meets, bool &exact) {
  if (isnull || kb.bound.is_null) {
    meets = isnull && kb.bound.is_null;
    return 0;
  }
  if (cd.type->len < 0 && sm2::varlena_is_toast(whole)) {
    exact = false;
    meets = true;
    return 0;
  }
  std::string k;
  const std::string_view payload =
      cd.type->len < 0 ? sm2::varlena_payload(whole) : whole;
  if (cd.type->key_encode(payload, cd.typmod, cd.collation, k) != 0) {
    return -1;
  }
  meets = key_meets(kb, k);
  return 0;
}

/*
 * Test each keyed bound of f on the rows of the row group: on the codes
 * of its column's dictionary (sm2::cg_code_ranges), else on the key of each
 * row's value. A row that fails one is marked not valid, as a deleted row
 * is. exact is false if a long value could not be tested. Returns 0, 1 if
 * no row of the row group can meet a bound, so it has no batch, or -1.
 */
int keyed_rows(col_filter_t *f, uint32_t n, bool &exact) {
  rg_read_t &r = f->scan->rg;
  const table_def_t &def = tbl_def(f->table);
  std::vector<sm2::cg_code_range_t> ranges;
  exact = true;
  for (const col_bound_t &kb : f->keyed) {
    const int32_t att = kb.attnum;
    const column_def_t &cd = def.columns[att];
    sm2::cg_vec_t v;
    bool by_codes = false;
    if (r.cgs[att]) {
      sm2::cg_vec(r.cgs[att], v);
      if (v.n != n) {
        return sm1::seterr(sm1::SM_ERR_CORRUPT, "column store: a CG's rows");
      }
      // The CG's statistics are in the row group's metadata.
      const rg_col_t *col = nullptr;
      for (const rg_col_t &x : r.meta.cols) {
        if (x.attnum == att) {
          col = &x;
        }
      }
      if (nullptr == col) {
        return sm1::seterr(sm1::SM_ERR_CORRUPT, "column store: a CG's stats");
      }
      const int rc =
          sm2::cg_code_ranges({cd.type, cd.typmod, cd.collation}, col->stats,
                              r.cgs[att], kb.bound, ranges);
      if (rc < 0) {
        return -1;
      }
      by_codes = 1 == rc;
    }
    f->keyed_match.assign(n, 0);
    if (by_codes) {
      // A <> is the codes between the runs of the value.
      if (kb.negate) {
        std::vector<sm2::cg_code_range_t> in;
        uint32_t at = 0;
        for (const sm2::cg_code_range_t &cr : ranges) {
          if (cr.lo > at) {
            in.push_back({at, cr.lo});
          }
          at = cr.hi;
        }
        if (at < v.dict_n) {
          in.push_back({at, v.dict_n});
        }
        ranges = std::move(in);
      }
      if (ranges.empty()) {
        return 1; // no value of the dictionary meets it
      }
      // The CG's flags, and the rows not valid already: a row of neither
      // kind is tested.
      const uint8_t *fl = v.flags;
      if (!f->invalid.empty()) {
        f->keyed_flags.resize(n);
        if (fl) {
          memcpy(f->keyed_flags.data(), fl, n);
        } else {
          std::fill(f->keyed_flags.begin(), f->keyed_flags.end(), 0);
        }
        for (uint32_t i = 0; i < n; i++) {
          f->keyed_flags[i] |= f->invalid[i];
        }
        fl = f->keyed_flags.data();
      }
      // A row meets the bound if its code is in a range.
      for (const sm2::cg_code_range_t &cr : ranges) {
        int16_t lo = static_cast<int16_t>(cr.lo),
                hi = static_cast<int16_t>(cr.hi);
        const ty_arg_t args[3] = {
            {v.codes, fl}, {&lo, nullptr}, {&hi, nullptr}};
        ty_result_t res;
        if (ty_run(f->code_run, n, args, &res) != 0) {
          return ty_failed();
        }
        const uint8_t *val = static_cast<const uint8_t *>(res.values);
        for (uint32_t i = 0; i < n; i++) {
          if (0 != val[i] && !(res.flags && (res.flags[i] & TY_VEC_SKIP))) {
            f->keyed_match[i] = 1;
          }
        }
      }
    } else if (r.cgs[att] && f->codes_only) {
      // A row cursor does not pay for a key of each row: the caller
      // tests the rows.
      exact = false;
      continue;
    } else if (r.cgs[att]) {
      // No dictionary, or keys of another version of the order: the key
      // of each row's value, of the rows not valid yet.
      for (uint32_t i = 0; i < n; i++) {
        if (!f->invalid.empty() && f->invalid[i]) {
          continue;
        }
        std::string_view whole;
        bool meets = false;
        const bool isnull = 1 == sm2::cg_get(r.cgs[att], i, whole);
        if (value_meets(cd, kb, isnull, whole, meets, exact) != 0) {
          return -1;
        }
        f->keyed_match[i] = meets;
      }
    } else {
      // A column added since the seal has no CG: its missing value in
      // every row, or null if it was added with none.
      const bool has = r.added[att] && cd.missing;
      bool meets = false;
      if (value_meets(cd, kb, !has, has ? *cd.missing : "", meets, exact) !=
          0) {
        return -1;
      }
      std::fill(f->keyed_match.begin(), f->keyed_match.end(), meets);
    }
    if (f->invalid.empty()) {
      f->invalid.assign(n, 0);
    }
    bool any = false;
    for (uint32_t i = 0; i < n; i++) {
      if (f->keyed_match[i]) {
        any = true;
      } else {
        f->invalid[i] = TY_VEC_NOTVALID;
      }
    }
    if (!any) {
      return 1;
    }
  }
  return 0;
}

/* The next batch from the row group c->rg of f's scan; 1 if it has none. */
int rg_batch(col_filter_t *f, col_batch_t &batch) {
  col_scan_t *c = f->scan;
  rg_read_t &r = c->rg;
  const table_def_t &def = tbl_def(f->table);
  const uint32_t n = sm2::cg_rows(r.ids);
  // 1. The _ids, as a flat array.
  sm2::cg_vec_t iv;
  sm2::cg_vec(r.ids, iv);
  if (iv.n != n) {
    return sm1::seterr(sm1::SM_ERR_CORRUPT, "column store: an _id CG's rows");
  }
  const uint64_t *ids =
      static_cast<const uint64_t *>(flat_values(iv, 8, f->id_bytes));
  // 2. The rows not to compute: deleted, or past the _id range. Most
  //    row groups have none: then no flag is written.
  f->invalid.clear();
  uint32_t skipped = 0;
  const bool ranged = f->first > 0 || f->last < UINT64_MAX;
  if (r.ndeleted > 0 || ranged) {
    f->invalid.assign(n, 0);
    for (uint32_t i = 0; i < n; i++) {
      if ((i < r.deleted.size() && r.deleted[i]) || ids[i] < f->first ||
          ids[i] > f->last) {
        f->invalid[i] = TY_VEC_NOTVALID;
        skipped++;
      }
    }
    if (0 == skipped) {
      f->invalid.clear();
    }
  }
  // 3. The keyed bounds, on the dictionaries' codes.
  bool exact = true;
  if (!f->keyed.empty()) {
    const int k = keyed_rows(f, n, exact);
    if (k != 0) {
      return k;
    }
  }
  // 4. Each parameter's column as a vector.
  const size_t np = f->attnums.size();
  std::vector<ty_arg_t> args(np + f->sslots.size());
  for (size_t j = 0; j < f->sslots.size(); j++) {
    args[np + j].values = &f->sslots[j];
    args[np + j].flags = nullptr;
  }
  for (size_t p = 0; p < np; p++) {
    const int32_t att = f->attnums[p];
    const uint32_t len = eval_size(f->types[p]);
    const uint8_t *fl = nullptr;
    bool own_flags = false; /* fl is f->flags[p] */
    if (r.cgs[att]) {
      sm2::cg_vec_t v;
      sm2::cg_vec(r.cgs[att], v);
      if (v.n != n) {
        return sm1::seterr(sm1::SM_ERR_CORRUPT, "column store: a CG's rows");
      }
      args[p].values = flat_values(v, len, f->values[p]);
      fl = v.flags;
    } else {
      // A column added since the seal has no CG: its missing value in
      // every row, or null if it was added with none.
      const column_def_t &cd = def.columns[att];
      f->values[p].assign(size_t(n) * len, 0);
      f->flags[p].assign(n, 0);
      if (!r.added[att] || !cd.missing) {
        std::fill(f->flags[p].begin(), f->flags[p].end(), TY_VEC_NULL);
      } else if (cd.missing->size() != len) {
        return sm1::seterr(sm1::SM_ERR_CORRUPT,
                           "column store: a missing value's width");
      } else {
        for (uint32_t i = 0; i < n; i++) {
          memcpy(f->values[p].data() + size_t(i) * len, cd.missing->data(),
                 len);
        }
      }
      args[p].values = f->values[p].data();
      fl = f->flags[p].data();
      own_flags = true;
    }
    // The flags change only if a row is not to be computed. NULLs
    // and dead rows are rare: the usual column passes its own.
    if (!f->invalid.empty()) {
      std::vector<uint8_t> &out = f->flags[p];
      if (!own_flags) {
        out.resize(n);
        if (fl) {
          memcpy(out.data(), fl, n);
        } else {
          std::fill(out.begin(), out.end(), 0);
        }
      }
      for (uint32_t i = 0; i < n; i++) {
        out[i] |= f->invalid[i];
      }
      fl = out.data();
    }
    args[p].flags = fl;
  }
  // 5. Run the program: with none, every row not marked is a match.
  f->match.resize(n);
  if (f->prog) {
    if (run_batch(f, n, args.data(), f->match.data()) != 0) {
      return -1;
    }
  } else {
    for (uint32_t i = 0; i < n; i++) {
      f->match[i] = f->invalid.empty() || 0 == f->invalid[i];
    }
  }
  batch.exact = exact;
  batch.n = n;
  batch.rg_id = r.rg_id;
  batch.ver = r.ver;
  batch.ids = ids;
  batch.match = f->match.data();
  return 0;
}

/*
 * Test a delta row, tuple, by f's keyed bounds and its program, into m: 1
 * if it meets all, else 0. exact is false if a long value was not tested.
 * Returns 0 or -1.
 */
int delta_row(col_filter_t *f, std::string_view tuple, uint8_t &m,
              bool &exact) {
  const table_def_t &def = tbl_def(f->table);
  const size_t ncols = def.columns.size();
  const size_t np = f->attnums.size();
  // The columns to read: those of the tests, or all, if a program is
  // run.
  const size_t nread = f->direct ? f->row_n : ncols;
  // No row is excluded: a row group's rows, tested before, left their
  // flags, and run_batch reads them.
  f->invalid.clear();
  // The buffers are made on the first row.
  if (f->row_d.size() != ncols) {
    f->row_d.assign(ncols, 0);
    f->row_null.reset(new bool[ncols]);
    f->row_slot.assign(np, 0);
    f->row_flag.assign(np, 0);
    f->row_args.assign(np + f->sslots.size(), ty_arg_t());
    for (size_t j = 0; j < f->sslots.size(); j++) {
      f->row_args[np + j].values = &f->sslots[j];
      f->row_args[np + j].flags = nullptr;
    }
    for (size_t p = 0; p < np; p++) {
      f->row_args[p].values = &f->row_slot[p];
      f->row_args[p].flags = &f->row_flag[p];
    }
  }
  std::vector<sm2::datum_t> &d = f->row_d;
  bool *isnull = f->row_null.get();
  if (f->direct) {
    // 1. Read the columns up to the last a test needs.
    sm2::tup_reader_t reader;
    std::fill(isnull, isnull + nread, true);
    if (sm2::tup_read_begin(def.desc, tuple, reader) != 0 ||
        sm2::tup_read(reader, nread, d, std::span<bool>(isnull, nread)) != 0) {
      return -1;
    }
  } else if (sm2::tup_deform(def.desc, tuple, d,
                             std::span<bool>(isnull, ncols)) != 0) {
    return -1;
  }
  // 2. The keyed bounds, by the key of each value: a delta row has no
  //    dictionary.
  for (const col_bound_t &kb : f->keyed) {
    const column_def_t &cd = def.columns[kb.attnum];
    std::string_view whole;
    bool meets = false;
    if (!isnull[kb.attnum] &&
        sm2::datum_bytes(cd.type, cd.typmod, d[kb.attnum], whole) != 0) {
      return -1;
    }
    if (value_meets(cd, kb, isnull[kb.attnum], whole, meets, exact) != 0) {
      return -1;
    }
    if (!meets) {
      m = 0;
      return 0;
    }
  }
  // 3. The numeric predicates, on the datums.
  if (f->direct) {
    for (const delta_pred_t &dp : f->dpreds) {
      uint64_t slot = 0;
      if (!isnull[dp.att]) {
        datum_to_slot(dp.type, d[dp.att], slot);
      }
      if (!dpred_meets(dp, isnull[dp.att], slot)) {
        m = 0;
        return 0;
      }
    }
    m = 1;
    return 0;
  }
  // 4. Else the program, on one row: with none, a row is a match.
  for (size_t p = 0; p < np; p++) {
    const int32_t att = f->attnums[p];
    f->row_flag[p] = isnull[att] ? TY_VEC_NULL : 0;
    datum_to_slot(f->types[p], isnull[att] ? 0 : d[att], f->row_slot[p]);
  }
  m = 1;
  if (f->prog && run_batch(f, 1, f->row_args.data(), &m) != 0) {
    return -1;
  }
  return 0;
}

/*
 * The next batch of delta rows: each row is a run of its own, of one
 * row. 0, or 1 if there is none, or -1.
 */
int delta_batch(col_filter_t *f, col_batch_t &batch) {
  if (f->delta_end) {
    return 1;
  }
  f->id_list.clear();
  f->match.clear();
  f->invalid.clear();
  uint64_t id;
  std::string_view tuple;
  bool exact = true;
  int rc = 0;
  while (f->id_list.size() < TY_CHUNK_ITEM_MAX &&
         (rc = tbl_scannxt(f->delta, id, tuple)) == 0) {
    if (id < f->first || id > f->last) {
      f->id_list.push_back(id);
      f->match.push_back(0);
      continue;
    }
    uint8_t m = 0;
    if (delta_row(f, tuple, m, exact) != 0) {
      return -1;
    }
    f->match.push_back(m);
    f->id_list.push_back(id);
  }
  if (rc < 0) {
    return -1;
  }
  f->delta_end = 1 == rc;
  if (f->id_list.empty()) {
    return 1;
  }
  batch.n = static_cast<uint32_t>(f->id_list.size());
  batch.rg_id = 0;
  batch.ver = 0;
  batch.exact = exact;
  batch.ids = f->id_list.data();
  batch.match = f->match.data();
  return 0;
}

} // namespace

namespace {

/*
 * Open a filter: tbl_filter_open's, with the program's scalar parameters
 * after its vectors, of types stypes, values in slots. with_delta: also
 * open the delta store's cursor, as a filter that hands out batches does.
 */
int open_filter(table_t *table, std::string_view program,
                std::vector<int32_t> attnums,
                const std::vector<ty_eval_type_t> &stypes,
                std::vector<uint64_t> slots, std::vector<col_bound_t> bounds,
                std::vector<col_bound_t> keyed, uint64_t first, uint64_t last,
                bool with_delta, col_filter_t *&out) {
  out = nullptr;
  const table_def_t &def = tbl_def(table);
  if (!def.column_store) {
    return invalid("the table is not a column store table");
  }
  col_filter_t *f = new col_filter_t;
  // Any failure below closes what is open so far.
  auto fail = [&](int rc) {
    tbl_filter_close(f);
    return rc;
  };
  f->table = table;
  f->first = first;
  f->last = last;
  f->sslots = std::move(slots);
  std::vector<uint8_t> cols(def.columns.size(), false);
  // 1. Compile the program, and check it against the columns.
  if (program.empty()) {
    if (!attnums.empty() || !stypes.empty()) {
      return fail(invalid("columns given with no program"));
    }
  } else {
    if (ty_prog_compile(program.data(), program.size(), &f->prog) != 0) {
      return fail(ty_failed());
    }
    if (ty_prog_nparams(f->prog) != attnums.size() + stypes.size()) {
      return fail(invalid("the program's parameters and the columns differ"));
    }
    for (size_t j = 0; j < stypes.size(); j++) {
      const ty_eval_slot_t want = ty_prog_param(f->prog, attnums.size() + j);
      if (want.vec || want.type != stypes[j]) {
        return fail(invalid("a scalar parameter is not of its type"));
      }
    }
  }
  for (size_t p = 0; p < attnums.size(); p++) {
    const int32_t att = attnums[p];
    if (att < 0 || static_cast<size_t>(att) >= def.columns.size() ||
        def.columns[att].dropped) {
      return fail(invalid("no such column"));
    }
    ty_eval_type_t t;
    const ty_eval_slot_t want = ty_prog_param(f->prog, p);
    if (!eval_type_of(def.columns[att].type, t) || t != want.type) {
      return fail(invalid("column " + def.columns[att].name +
                          " is not of its parameter's type"));
    }
    if (!want.vec) {
      return fail(invalid("a parameter is not a vector"));
    }
    f->types.push_back(t);
    cols[att] = true;
  }
  if (f->prog) {
    const ty_eval_slot_t res = ty_prog_result(f->prog);
    if (TY_EVAL_BOOL != res.type || !res.vec) {
      return fail(invalid("the result is not a vector of bool"));
    }
  }
  f->attnums = std::move(attnums);
  f->values.resize(f->attnums.size());
  f->flags.resize(f->attnums.size());
  // 2. The keyed bounds: their columns are read, and they prune too.
  for (const col_bound_t &kb : keyed) {
    if (kb.attnum < 0 || static_cast<size_t>(kb.attnum) >= def.columns.size() ||
        def.columns[kb.attnum].dropped) {
      return fail(invalid("no such column"));
    }
    cols[kb.attnum] = true;
    // A bound of values it must not equal prunes only the row
    // groups of nulls.
    if (kb.negate) {
      col_bound_t pb;
      pb.attnum = kb.attnum;
      pb.bound.not_null = true;
      bounds.push_back(std::move(pb));
    } else {
      bounds.push_back(kb);
    }
  }
  f->keyed = std::move(keyed);
  // 3. A run for the largest batch: a row group's rows.
  if (f->prog && ty_run_new(f->prog, TY_CHUNK_READ_MAX, &f->run) != 0) {
    return fail(ty_failed());
  }
  if (!f->keyed.empty() &&
      (ty_prog_compile(code_program.data(), code_program.size(),
                       &f->code_prog) != 0 ||
       ty_run_new(f->code_prog, TY_CHUNK_READ_MAX, &f->code_run) != 0)) {
    return fail(ty_failed());
  }
  // 4. The row groups, pruned by the bounds, reading these columns;
  // 5. then the delta store, at the list's snapshot: a seal between the
  // two would move rows from the delta store to a row group the list
  // does not hold.
  std::optional<stmt_t> snapshot;
  if (at_one_snapshot(
          tbl_session(table),
          [&] {
            if (col_scan_open(table, std::move(cols), std::move(bounds), first,
                              last, f->scan) != 0) {
              return -1;
            }
            if (with_delta && col_open_hook) {
              col_open_hook();
            }
            return with_delta ? tbl_scan_delta(table, f->delta) : 0;
          },
          &snapshot) != 0) {
    return fail(-1);
  }
  f->scan->snapshot = snapshot;
  out = f;
  return 0;
}

} // namespace

/* Open a filter on a program; see sm3.h. */
int tbl_filter_open(table_t *table, std::string_view program,
                    std::vector<int32_t> attnums,
                    std::vector<col_bound_t> bounds,
                    std::vector<col_bound_t> keyed, uint64_t first,
                    uint64_t last, col_filter_t *&out) {
  return open_filter(table, program, std::move(attnums), {}, {},
                     std::move(bounds), std::move(keyed), first, last, true,
                     out);
}

namespace {

/* The short name of a type of the language, as its text has it. */
const char *eval_name(ty_eval_type_t t) {
  static const char *const name[] = {"i16", "i32", "i64", "f32", "f64", "bool"};
  return name[int(t)];
}

/* The key of datum d of column cd, into key. Returns 0 or -1. */
int datum_key(const column_def_t &cd, sm2::datum_t d, std::string &key) {
  std::string_view bytes;
  if (sm2::datum_bytes(cd.type, cd.typmod, d, bytes) != 0) {
    return -1;
  }
  if (cd.type->len < 0) {
    bytes = sm2::varlena_payload(bytes);
  }
  key.clear();
  return cd.type->key_encode(bytes, cd.typmod, cd.collation, key);
}

/*
 * The bound of predicate p, on a column of cd, as the zonemap and the
 * filter take it (../COLSTORE.md §6.2). A comparison is a test of rows
 * that are not null. Returns 0 or -1.
 */
int pred_bound(const column_def_t &cd, const col_pred_t &p,
               sm2::cg_bound_t &b) {
  std::string k;
  switch (p.op) {
  case col_op_t::eq:
    if (datum_key(cd, p.value, k) != 0) {
      return -1;
    }
    b.has_in = true;
    b.in.push_back(k);
    break;
  case col_op_t::lt:
  case col_op_t::le:
    if (datum_key(cd, p.value, k) != 0) {
      return -1;
    }
    b.has_hi = true;
    b.hi_incl = col_op_t::le == p.op;
    b.hi = k;
    break;
  case col_op_t::gt:
  case col_op_t::ge:
    if (datum_key(cd, p.value, k) != 0) {
      return -1;
    }
    b.has_lo = true;
    b.lo_incl = col_op_t::ge == p.op;
    b.lo = k;
    break;
  case col_op_t::in:
    b.has_in = true;
    for (sm2::datum_t d : p.in) {
      if (datum_key(cd, d, k) != 0) {
        return -1;
      }
      b.in.push_back(k);
    }
    break;
  case col_op_t::is_null:
    b.is_null = true;
    return 0;
  case col_op_t::ne:
  case col_op_t::not_null:
    break;
  }
  b.not_null = true;
  return 0;
}

} // namespace

namespace {

/*
 * The forms terms joined by the form op, a boolean operator of two
 * operands, as a balanced tree: a chain of a long list is deeper than the
 * parser allows. terms is not empty.
 */
std::string join_balanced(const char *op, std::vector<std::string> terms) {
  // 1. Join the terms in pairs, and keep an odd one for the next pass.
  // 2. Repeat until one term is left.
  while (terms.size() > 1) {
    std::vector<std::string> up;
    for (size_t i = 0; i + 1 < terms.size(); i += 2) {
      up.push_back(std::string("(") + op + " " + terms[i] + " " + terms[i + 1] +
                   ")");
    }
    if (terms.size() % 2) {
      up.push_back(std::move(terms.back()));
    }
    terms = std::move(up);
  }
  return std::move(terms[0]);
}

/* Refuse predicates on a column that def has not, or has dropped. */
int check_filters(const table_def_t &def, const col_filters_t &filters) {
  if (filters.size() > def.columns.size()) {
    return invalid("a filter for a column the table has not");
  }
  for (size_t att = 0; att < filters.size(); att++) {
    if (!filters[att].empty() && def.columns[att].dropped) {
      return invalid("no such column");
    }
  }
  return 0;
}

/*
 * Open a filter by predicates on columns, tbl_filter_open's; with_delta
 * as open_filter's.
 */
int open_by_filters(table_t *table, const col_filters_t &filters,
                    uint64_t first, uint64_t last, bool with_delta,
                    col_filter_t *&out) {
  out = nullptr;
  const table_def_t &def = tbl_def(table);
  if (!def.column_store) {
    return invalid("the table is not a column store table");
  }
  if (check_filters(def, filters) != 0) {
    return -1;
  }
  std::vector<int32_t> attnums;
  std::vector<ty_eval_type_t> stypes;
  std::vector<uint64_t> slots;
  std::vector<col_bound_t> bounds, keyed;
  std::vector<delta_pred_t> dpreds;
  std::string vdecl, sdecl;
  // The tests of all the predicates, to be joined by and.
  std::vector<std::string> conj;
  for (size_t att = 0; att < filters.size(); att++) {
    if (filters[att].empty()) {
      continue;
    }
    const column_def_t &cd = def.columns[att];
    ty_eval_type_t t = TY_EVAL_I32;
    const bool numeric = eval_type_of(cd.type, t);
    const std::string tn = eval_name(t), col = "c" + std::to_string(att);
    bool declared = false;
    for (const col_pred_t &p : filters[att]) {
      // 1. The bound: it prunes. A column ty has no type of tests it
      //    by the keys of its values; ne is the one key it must not be.
      col_bound_t b;
      b.attnum = static_cast<int32_t>(att);
      if (pred_bound(cd, p, b.bound) != 0) {
        return -1;
      }
      if (!numeric) {
        if (col_op_t::ne == p.op) {
          std::string k;
          if (datum_key(cd, p.value, k) != 0) {
            return -1;
          }
          b.bound.has_in = true;
          b.bound.in.push_back(std::move(k));
          b.negate = true;
        }
        keyed.push_back(std::move(b));
        continue;
      }
      bounds.push_back(std::move(b));
      // 2. The test, as program text over the column and scalar
      //    constants.
      if (!declared) {
        attnums.push_back(static_cast<int32_t>(att));
        vdecl += " " + col + ":" + tn + ".v";
        declared = true;
      }
      // A constant is a scalar parameter: no text for a float.
      auto konst = [&](sm2::datum_t d) {
        const std::string k = "k" + std::to_string(slots.size());
        uint64_t slot = 0;
        datum_to_slot(t, d, slot);
        slots.push_back(slot);
        stypes.push_back(t);
        sdecl += " " + k + ":" + tn;
        return "(splat." + tn + " " + k + ")";
      };
      auto cmp = [&](const char *op, sm2::datum_t d) {
        return "(cmp." + std::string(op) + "." + tn + ".v " + col + " " +
               konst(d) + ")";
      };
      std::string e;
      switch (p.op) {
      case col_op_t::eq:
        e = cmp("eq", p.value);
        break;
      case col_op_t::ne:
        e = cmp("ne", p.value);
        break;
      case col_op_t::lt:
        e = cmp("lt", p.value);
        break;
      case col_op_t::le:
        e = cmp("le", p.value);
        break;
      case col_op_t::gt:
        e = cmp("gt", p.value);
        break;
      case col_op_t::ge:
        e = cmp("ge", p.value);
        break;
      case col_op_t::in:
        // An empty set is false for every row.
        e = "(cmp.ne." + tn + ".v " + col + " " + col + ")";
        if (!p.in.empty()) {
          std::vector<std::string> terms;
          for (size_t i = 0; i < p.in.size(); i++) {
            terms.push_back(cmp("eq", p.in[i]));
          }
          e = join_balanced("or.bool.v", std::move(terms));
        }
        break;
      case col_op_t::is_null:
        e = "(isnull." + tn + ".v " + col + ")";
        break;
      case col_op_t::not_null:
        e = "(isnotnull." + tn + ".v " + col + ")";
        break;
      }
      conj.push_back(std::move(e));
      // The same test, for a delta row, on its datum.
      delta_pred_t dp;
      dp.att = static_cast<int32_t>(att);
      dp.type = t;
      dp.op = p.op;
      if (col_op_t::in == p.op) {
        for (sm2::datum_t v : p.in) {
          uint64_t slot = 0;
          datum_to_slot(t, v, slot);
          dp.in.push_back(slot);
        }
      } else {
        datum_to_slot(t, p.value, dp.value);
      }
      dpreds.push_back(std::move(dp));
    }
  }
  // A long conjunction is a balanced tree too, not a chain.
  const std::string body = conj.empty()
                               ? std::string()
                               : join_balanced("and.bool.v", std::move(conj));
  const std::string program = body.empty() ? std::string()
                                           : "(fn [" + vdecl.substr(1) +
                                                 (sdecl.empty() ? "" : sdecl) +
                                                 "] " + body + ")";
  const int rc = open_filter(table, program, std::move(attnums), stypes,
                             std::move(slots), std::move(bounds),
                             std::move(keyed), first, last, with_delta, out);
  if (0 != rc) {
    return rc;
  }
  // A delta row is tested on its datums: the columns to read are those of
  // the tests.
  out->direct = true;
  out->dpreds = std::move(dpreds);
  for (const delta_pred_t &dp : out->dpreds) {
    out->row_n = std::max(out->row_n, static_cast<size_t>(dp.att) + 1);
  }
  for (const col_bound_t &kb : out->keyed) {
    out->row_n = std::max(out->row_n, static_cast<size_t>(kb.attnum) + 1);
  }
  return 0;
}

} // namespace

/* Open a scan whose predicates prune row groups only; see sm3.h. */
int tbl_scan_pruned(table_t *table, std::vector<uint8_t> cols,
                    const col_filters_t &filters, uint64_t first, uint64_t last,
                    scan_t *&out) {
  const table_def_t &def = tbl_def(table);
  if (def.column_store && check_filters(def, filters) != 0) {
    return -1;
  }
  std::vector<col_bound_t> bounds;
  for (size_t att = 0; def.column_store && att < filters.size(); att++) {
    for (const col_pred_t &p : filters[att]) {
      // A "not equal" bound would prune nothing: a zonemap holds ranges.
      if (col_op_t::ne == p.op) {
        continue;
      }
      col_bound_t b;
      b.attnum = static_cast<int32_t>(att);
      if (pred_bound(def.columns[att], p, b.bound) != 0) {
        return -1;
      }
      bounds.push_back(std::move(b));
    }
  }
  return tbl_scan_columns(table, std::move(cols), std::move(bounds), first,
                          last, out);
}

/* Open a filter by predicates on columns; see sm3.h. */
int tbl_filter_open(table_t *table, const col_filters_t &filters,
                    uint64_t first, uint64_t last, col_filter_t *&out) {
  return open_by_filters(table, filters, first, last, true, out);
}

/* The next batch of a filter; see sm3.h. */
int tbl_filter_next(col_filter_t *f, col_batch_t &batch) {
  batch = col_batch_t();
  for (;;) {
    if (f->scan->open) {
      // The last batch viewed this row group.
      rg_read_close(f->scan->rg);
      f->scan->open = false;
    }
    if (f->delta_done) {
      return delta_batch(f, batch);
    }
    int a = col_scan_advance(f->scan);
    if (a < 0) {
      return -1;
    }
    if (a > 0) {
      f->delta_done = true;
      continue;
    }
    // A row group that has no batch, as no row can meet a keyed
    // bound, is skipped.
    int rc = rg_batch(f, batch);
    if (1 != rc) {
      return rc;
    }
  }
}

/* Close a filter; see sm3.h. */
void tbl_filter_close(col_filter_t *f) {
  if (nullptr == f) {
    return;
  }
  if (f->scan && !f->shared) {
    if (f->scan->open) {
      rg_read_close(f->scan->rg);
    }
    col_scan_close(f->scan);
  }
  if (f->delta) {
    tbl_scanend(f->delta);
  }
  ty_run_free(f->run);
  ty_prog_free(f->prog);
  ty_run_free(f->code_run);
  ty_prog_free(f->code_prog);
  delete f;
}

} // namespace sm3

namespace sm3 {

/* Test the open row group of c by its filter; see colstore.h. */
int col_scan_filter_rg(col_scan_t *c) {
  col_batch_t batch;
  const int rc = rg_batch(c->filter, batch);
  c->match = 0 == rc ? batch.match : nullptr;
  return rc;
}

/* Free the filter of a row cursor; see colstore.h. */
void col_scan_filter_free(col_filter_t *f) {
  if (f) {
    f->shared = true;
    tbl_filter_close(f);
  }
}

/* Attach a filter of filters to the row group scan of cursor; see sm3.h. */
int tbl_filter_attach(table_t *table, const col_filters_t &filters,
                      std::vector<uint8_t> cols, uint64_t first, uint64_t last,
                      col_scan_t *&out) {
  out = nullptr;
  col_filter_t *f = nullptr;
  // The cursor reads the delta store itself: the filter opens no cursor on it.
  if (open_by_filters(table, filters, first, last, false, f) != 0) {
    return -1;
  }
  // 1. The scan reads the filter's columns, and the caller's.
  if (cols.empty()) {
    f->scan->cols.clear();
  } else if (!f->scan->cols.empty()) {
    cols.resize(std::max(cols.size(), f->scan->cols.size()));
    for (size_t i = 0; i < f->scan->cols.size(); i++) {
      cols[i] = cols[i] || f->scan->cols[i];
    }
    f->scan->cols = std::move(cols);
  }
  f->scan->filter = f;
  f->codes_only = true;
  out = f->scan;
  return 0;
}

} // namespace sm3

namespace sm3 {

/* Test a delta row of a row cursor; see colstore.h. */
int col_filter_delta_row(col_filter_t *f, std::string_view tuple, bool &keep) {
  uint8_t m = 0;
  bool exact = true;
  if (delta_row(f, tuple, m, exact) != 0) {
    return -1;
  }
  keep = 0 != m;
  return 0;
}

} // namespace sm3
