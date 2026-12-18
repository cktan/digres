/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * cg.cc -- the Column Store's column group (../COLSTORE.md §5, §6):
 * one column's chunk of one row group. The chunk is ty's
 * (../../../ty/include/ty_chunk.h). Here is what a column of a type
 * adds to it: its keys, its collation's version, and sm's errors.
 */

#include "sm2.h"

#include "collation.h"

#include <algorithm>

namespace {

static_assert(sm2::varlena_toast == TY_CHUNK_PTR_MARK);
static_assert(sm2::annex_tag == TY_CHUNK_EXT_TAG);
static_assert(sm2::annex_ptr_len == TY_CHUNK_EXT_LEN);

/* Record ty's error as sm's; returns -1. */
int ty_failed() {
  sm1::errnum_t code;
  switch (ty_errnum()) {
  case TY_ERR_CORRUPT:
    code = sm1::SM_ERR_CORRUPT;
    break;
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

/* Key the datum of text t, if the type takes it; else leave k empty. */
void special_key(const sm2::cg_column_t &col, std::string_view t,
                 std::string &k) {
  std::string d;
  // A type with no such value refuses the text: not an error here.
  if (col.type->in(t, col.typmod, d) != 0 ||
      col.type->key_encode(d, col.typmod, col.collation, k) != 0) {
    k.clear();
    sm1::reseterr();
  }
}

/*
 * Whether t has NaN or an infinity, values that sort outside its
 * finite ones (../../COLSTORE.md §6.1). A string type is not one: its
 * in takes any text, 'NaN' as any other.
 */
bool has_specials(const sm2::type_t *t) {
  return t == &sm2::type_float4 || t == &sm2::type_float8 ||
         t == &sm2::type_date || t == &sm2::type_timestamp ||
         t == &sm2::type_timestamptz || t == &sm2::type_interval;
}

/* What a chunk is told of col's type: its width, and whether an integer. */
ty_chunk_type_t chunk_type(const sm2::type_t *t) {
  return {t->len,
          t == &sm2::type_int2 || t == &sm2::type_int4 || t == &sm2::type_int8};
}

/*
 * What ty is told of a column, for one call of it: the description, the
 * special keys it views, and whether the key function failed, with sm's
 * error then set.
 */
struct column_t {
  const sm2::cg_column_t &col;
  std::string nan, pos_inf, neg_inf;
  bool failed = false;
  ty_chunk_desc_t desc;

  /*
   * Describe c. specials keys its NaN and infinities, by their text, as
   * PostgreSQL's; a type with none keeps every value in min and max.
   */
  column_t(const sm2::cg_column_t &c, bool specials) : col(c) {
    if (specials && has_specials(col.type)) {
      special_key(col, "NaN", nan);
      special_key(col, "Infinity", pos_inf);
      special_key(col, "-Infinity", neg_inf);
      if (pos_inf.empty()) {
        special_key(col, "infinity", pos_inf);
      }
      if (neg_inf.empty()) {
        special_key(col, "-infinity", neg_inf);
      }
    }
    desc = {chunk_type(col.type), key, this, nan, pos_inf, neg_inf, {}};
    if (col.collation) {
      desc.key_version = sm2::collation_version(col.collation);
    }
  }

  /* The key of value, by the column's type: ty_chunk_key_fn. */
  static int key(const void *ctx, std::string_view value, std::string &k) {
    column_t &c = *const_cast<column_t *>(static_cast<const column_t *>(ctx));
    if (c.col.type->key_encode(value, c.col.typmod, c.col.collation, k) != 0) {
      c.failed = true;
      return -1;
    }
    return 0;
  }
};

} // namespace

/* Append st's bytes; see sm2.h. */
int sm2::cg_stats_encode(const cg_stats_t &st, std::string &out) {
  return ty_chunk_stats_encode(st, out) != 0 ? ty_failed() : 0;
}

/* Read cg_stats_encode's bytes; see sm2.h. */
int sm2::cg_stats_decode(std::string_view &in, cg_stats_t &st) {
  return ty_chunk_stats_decode(in, st) != 0 ? ty_failed() : 0;
}

/* The key and hash of an annexed value; see sm2.h. */
int sm2::cg_annex_key(const cg_column_t &col, std::string_view value,
                      std::string &key, uint64_t &hash) {
  key.clear();
  if (col.type->key_encode(value, col.typmod, col.collation, key) != 0) {
    return -1;
  }
  hash = ty_chunk_key_hash(key);
  if (key.size() > cg_minmax_max) {
    key.resize(cg_minmax_max);
  }
  return 0;
}

/* Build a CG; see sm2.h. */
int sm2::cg_build(const cg_column_t &col, std::span<const cg_value_t> values,
                  cg_built_t &out) {
  column_t c(col, true);
  if (ty_chunk_build(c.desc, values, out) != 0) {
    return c.failed ? -1 : ty_failed();
  }
  return 0;
}

/* Check and decode a CG file; see sm2.h. */
int sm2::cg_open(std::string_view file, const type_t *type, cg_t *&out) {
  return ty_chunk_open(file, chunk_type(type), out) != 0 ? ty_failed() : 0;
}

/* Free a CG; see sm2.h. */
void sm2::cg_close(cg_t *cg) { ty_chunk_close(cg); }

/* The rows of a CG; see sm2.h. */
uint32_t sm2::cg_rows(const cg_t *cg) { return ty_chunk_rows(cg); }

/* A CG's arrays; see sm2.h. */
void sm2::cg_vec(const cg_t *cg, cg_vec_t &out) { ty_chunk_vec(cg, out); }

/* Row i of a CG; see sm2.h. */
int sm2::cg_get(const cg_t *cg, uint32_t i, std::string_view &datum) {
  return ty_chunk_get(cg, i, datum);
}

/* Whether a CG may hold a row meeting b; see sm2.h. */
bool sm2::cg_may_match(const cg_column_t &col, const cg_stats_t &st,
                       std::string_view filter, const cg_bound_t &b) {
  // The special keys are made only for a bound that compares them.
  const column_t c(col, b.has_lo || b.has_hi || b.has_in);
  return ty_chunk_may_match(c.desc, st, filter, b);
}

/* The codes of a dictionary whose values meet b; see sm2.h. */
int sm2::cg_code_ranges(const cg_column_t &col, const cg_stats_t &st,
                        const cg_t *cg, const cg_bound_t &b,
                        std::vector<cg_code_range_t> &out) {
  out.clear();
  cg_vec_t v;
  cg_vec(cg, v);
  if (0 == v.dict_n || b.is_null) {
    return 0;
  }
  // Keys of another version of their order may sort otherwise: the
  // dictionary's order says nothing (as ty_chunk_may_match's).
  if (st.key_version != column_t(col, false).desc.key_version) {
    return 0;
  }
  const uint32_t n = v.dict_n;
  std::string key;
  // The key of dictionary value i, into key.
  auto key_of = [&](uint32_t i) -> int {
    std::string_view d;
    key.clear();
    if (col.type->len >= 0) {
      d = std::string_view(static_cast<const char *>(v.values) +
                               size_t(i) * col.type->len,
                           col.type->len);
    } else {
      std::string_view whole;
      const char *p = static_cast<const char *const *>(v.values)[i];
      if (datum_bytes(col.type, col.typmod, datum_from_ptr(p), whole) != 0) {
        return -1;
      }
      d = varlena_payload(whole);
    }
    return col.type->key_encode(d, col.typmod, col.collation, key);
  };
  // The first value whose key is above x, or at or above it if not
  // upper: the dictionary is sorted by key.
  auto search = [&](const std::string &x, bool upper, uint32_t &at) -> int {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
      const uint32_t mid = lo + (hi - lo) / 2;
      if (key_of(mid) != 0) {
        return -1;
      }
      const int c = key.compare(x);
      if (upper ? c <= 0 : c < 0) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    at = lo;
    return 0;
  };
  // 1. The range of the lower and upper bounds.
  uint32_t start = 0, end = n;
  if (b.has_lo && search(b.lo, !b.lo_incl, start) != 0) {
    return -1;
  }
  if (b.has_hi && search(b.hi, b.hi_incl, end) != 0) {
    return -1;
  }
  // 2. An IN set: the run of each key, within that range.
  if (b.has_in) {
    for (const std::string &k : b.in) {
      uint32_t lo = 0, hi = 0;
      if (search(k, false, lo) != 0 || search(k, true, hi) != 0) {
        return -1;
      }
      lo = std::max(lo, start);
      hi = std::min(hi, end);
      if (lo < hi) {
        out.push_back({lo, hi});
      }
    }
    std::sort(out.begin(), out.end(),
              [](const cg_code_range_t &x, const cg_code_range_t &y) {
                return x.lo < y.lo;
              });
    // Join the runs that overlap or touch.
    size_t k = 0;
    for (size_t i = 0; i < out.size(); i++) {
      if (k > 0 && out[i].lo <= out[k - 1].hi) {
        out[k - 1].hi = std::max(out[k - 1].hi, out[i].hi);
      } else {
        out[k++] = out[i];
      }
    }
    out.resize(k);
  } else if (start < end) {
    out.push_back({start, end});
  }
  return 1;
}
