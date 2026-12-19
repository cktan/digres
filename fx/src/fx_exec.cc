/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_exec.cc -- the pipeline: scan a source, filter, then aggregate or
 * give columns. A batch is run on ty's vectors (FX_DESIGN.md section 4).
 *
 * The state of a row in a batch is one byte, live[i]: 0 if the row is
 * still in the pipeline, TY_VEC_NOTVALID if it is dead or the filter
 * dropped it. A column's flags are ty's (ty_vec.h), and the flags an
 * operation reads are the two together.
 */
#include <math.h>
#include <string.h>

#include <algorithm>
#include <new>
#include <type_traits>

#include "fx.h"
#include "fx_internal.h"
#include "ty_float.h"

namespace {

/* What one aggregate holds for one group while rows go by. */
struct cell_t {
  int64_t count = 0; /* rows counted, or rows with a value */
  int64_t i = 0;     /* a sum, a min or a max of integers */
  double d = 0;      /* a min or a max of floats */
};

/* The state of one aggregate: a cell for each group, or one cell if the
 * plan has no keys. */
struct agg_state_t {
  fx_agg_t agg;
  fx_type_t in_type;  /* the column's */
  fx_type_t out_type; /* the result's */
  std::vector<cell_t> cells;
};

/*
 * The groups of a plan with keys, in the order their keys first appear.
 * A key is a row of key_w bytes: for each key column a byte that is 1 for
 * a null, then the value's bytes, which are 0 for a null, so that equal
 * keys are equal bytes. slots is an open-addressing table of group
 * numbers plus 1, 0 for empty, with a power of 2 of entries.
 */
struct group_table_t {
  uint32_t key_w = 0;
  uint32_t n = 0;
  std::vector<uint8_t> keys;
  std::vector<uint64_t> hashes;
  std::vector<uint32_t> slots;
};

/* One column a plan uses, in the batch being run. */
struct column_t {
  bool used = false;
  const void *values = nullptr;   /* flat, n rows, this batch */
  const uint8_t *flags = nullptr; /* the column's own, or nullptr */
  std::vector<uint8_t> flat;      /* a dictionary column's rows */
  std::vector<uint8_t> merged;    /* live and flags together */
};

} // namespace

struct fx_exec_t {
  fx_plan_t plan;
  fx_source_t src;
  bool failed = false;
  bool source_done = false;
  bool done = false; /* every row is in: an aggregate's row is ready */
  bool grouped = false;
  uint32_t emit_next = 0; /* the next group to give */
  group_table_t groups;
  std::vector<uint32_t> gid; /* a batch's group of each row */
  std::vector<uint8_t> key_buf;
  ty_prog_t *prog = nullptr;
  ty_run_t *run = nullptr;
  fx_batch_t batch;
  std::vector<column_t> cols;
  std::vector<uint8_t> live;
  std::vector<agg_state_t> aggs;
  std::vector<std::vector<uint8_t>>
      out_values; /* a column's, or an aggregate's */
  std::vector<std::vector<uint8_t>> out_flags;
  std::vector<fx_type_t> out_types;

  /* Free the program and its run, and close the source. */
  ~fx_exec_t() {
    ty_run_free(run);
    ty_prog_free(prog);
    if (src.close)
      src.close(src.ctx);
  }
};

namespace {

/* Add the rows of one batch, where m[i] is 0, to an aggregate: each to
 * the cell of group gid[i], or to the one cell if gid is nullptr. */
template <class T>
int accumulate(agg_state_t &s, uint32_t n, const T *v, const uint8_t *m,
               const uint32_t *gid) {
  constexpr bool is_float = std::is_floating_point_v<T>;
  for (uint32_t r = 0; r < n; ++r) {
    if (m[r])
      continue;
    cell_t &c = s.cells[gid ? gid[r] : 0];
    switch (s.agg.kind) {
    case FX_AGG_SUM:
      if (__builtin_add_overflow(c.i, static_cast<int64_t>(v[r]), &c.i)) {
        // The sum of integers fits an int8 or it is an error, as in
        // PostgreSQL.
        ty_err_range();
        return fx_error_from_ty();
      }
      break;
    case FX_AGG_MIN:
    case FX_AGG_MAX: {
      const bool first = 0 == c.count;
      if constexpr (is_float) {
        // ty's smaller and larger are PostgreSQL's transition functions: NaN
        // is above every number, and on a tie the later value wins, so
        // that -0.0 and 0.0 follow the rows' order. A float's order is the
        // same in a double.
        const double cur = c.d, x = v[r];
        c.d = first                      ? x
              : FX_AGG_MIN == s.agg.kind ? ty_fp64_smaller(cur, x)
                                         : ty_fp64_larger(cur, x);
      } else {
        const int64_t cur = c.i, x = v[r];
        const bool take = FX_AGG_MIN == s.agg.kind ? x < cur : x > cur;
        if (first || take)
          c.i = x;
      }
      break;
    }
    default:
      break;
    }
    ++c.count;
  }
  return 0;
}

/* Gather a dictionary's rows into flat values of width w. */
template <class W>
int gather(uint32_t n, const uint16_t *codes, uint32_t dict_n, const void *dict,
           void *out) {
  const W *d = static_cast<const W *>(dict);
  W *o = static_cast<W *>(out);
  for (uint32_t r = 0; r < n; ++r) {
    if (codes[r] >= dict_n)
      return fx_set_error(FX_ERR_INVALID, "a dictionary code is out of range");
    o[r] = d[codes[r]];
  }
  return 0;
}

/* Compact the rows of a column whose flags have no NOTVALID: those
 * that are valid move to the front. Return their number. */
int squeeze_type(fx_type_t type, uint32_t n, uint8_t *flags, void *values) {
  switch (type) {
  case TY_EVAL_I16:
    return tyvec_squeeze(n, flags, static_cast<int16_t *>(values));
  case TY_EVAL_I32:
    return tyvec_squeeze(n, flags, static_cast<int32_t *>(values));
  case TY_EVAL_I64:
    return tyvec_squeeze(n, flags, static_cast<int64_t *>(values));
  case TY_EVAL_F32:
    return tyvec_squeeze(n, flags, static_cast<float *>(values));
  case TY_EVAL_F64:
    return tyvec_squeeze(n, flags, static_cast<double *>(values));
  case TY_EVAL_BOOL:
    return tyvec_squeeze(n, flags, static_cast<uint8_t *>(values));
  }
  return 0;
}

/* Add one batch's rows, where m is 0, of a column of type to an aggregate;
 * gid is as for accumulate. */
int accumulate_type(agg_state_t &s, fx_type_t type, uint32_t n,
                    const void *values, const uint8_t *m, const uint32_t *gid) {
  switch (type) {
  case TY_EVAL_I16:
    return accumulate(s, n, static_cast<const int16_t *>(values), m, gid);
  case TY_EVAL_I32:
    return accumulate(s, n, static_cast<const int32_t *>(values), m, gid);
  case TY_EVAL_I64:
    return accumulate(s, n, static_cast<const int64_t *>(values), m, gid);
  case TY_EVAL_F32:
    return accumulate(s, n, static_cast<const float *>(values), m, gid);
  case TY_EVAL_F64:
    return accumulate(s, n, static_cast<const double *>(values), m, gid);
  case TY_EVAL_BOOL:
    break;
  }
  return fx_set_error(FX_ERR_UNSUPPORTED, "an aggregate of a bool");
}

/* The number of rows of a batch whose state byte is 0. */
uint32_t count_live(const uint8_t *live, uint32_t n) {
  uint32_t k = 0;
  for (uint32_t r = 0; r < n; ++r)
    k += 0 == live[r];
  return k;
}

/* Take column c of the batch: read its flat values, gathering a
 * dictionary's, and its flags. */
int load_column(fx_exec_t &x, int32_t c) {
  column_t &col = x.cols[c];
  const ty_chunk_vec_t &vec = x.batch.cols[c];
  if (vec.n != x.batch.n || nullptr == vec.values)
    return fx_set_error(FX_ERR_INVALID, "a batch's column does not fit");
  col.flags = vec.flags;
  if (0 == vec.dict_n) {
    col.values = vec.values;
    return 0;
  }
  if (nullptr == vec.codes)
    return fx_set_error(FX_ERR_INVALID, "a dictionary has no codes");
  const uint32_t w = fx_type_width(x.plan.columns[c]);
  col.flat.resize(static_cast<size_t>(w) * x.batch.n);
  int rc = 0;
  switch (w) {
  case 1:
    rc = gather<uint8_t>(x.batch.n, vec.codes, vec.dict_n, vec.values,
                         col.flat.data());
    break;
  case 2:
    rc = gather<uint16_t>(x.batch.n, vec.codes, vec.dict_n, vec.values,
                          col.flat.data());
    break;
  case 4:
    rc = gather<uint32_t>(x.batch.n, vec.codes, vec.dict_n, vec.values,
                          col.flat.data());
    break;
  default:
    rc = gather<uint64_t>(x.batch.n, vec.codes, vec.dict_n, vec.values,
                          col.flat.data());
    break;
  }
  col.values = col.flat.data();
  return rc;
}

/* Make column c's merged flags: its own, and NOTVALID where a row is out. */
const uint8_t *merge_flags(fx_exec_t &x, int32_t c) {
  column_t &col = x.cols[c];
  memcpy(col.merged.data(), x.live.data(), x.batch.n);
  if (col.flags)
    ty_bitor_vec(x.batch.n, col.merged.data(), col.flags, nullptr);
  return col.merged.data();
}

/* Run the filter on the batch, and drop the rows it does not pass. */
int run_filter(fx_exec_t &x) {
  // A value that no column gives, such as a constant, carries no mark that a
  // row is dead, so ty would compute it for the dead rows too. With no row
  // live there is nothing to keep, and nothing that may fail.
  if (0 == count_live(x.live.data(), x.batch.n))
    return 0;
  const size_t np = x.plan.filter_cols.size();
  std::vector<ty_arg_t> args(np);
  for (size_t k = 0; k < np; ++k) {
    const int32_t c = x.plan.filter_cols[k];
    args[k] = {x.cols[c].values, merge_flags(x, c)};
  }
  ty_result_t res{};
  // A row not live is NOTVALID in the flags, so it is not computed and its
  // error is not raised.
  if (0 != ty_run(x.run, x.batch.n, args.data(), &res))
    return fx_error_from_ty();
  const uint8_t *rv = static_cast<const uint8_t *>(res.values);
  const uint8_t *rf = res.flags;
  for (uint32_t r = 0; r < x.batch.n; ++r) {
    if (x.live[r])
      continue;
    // Pass only a row that is true: false and null are dropped.
    if ((rf && (rf[r] & TY_VEC_SKIP)) || 0 == rv[r])
      x.live[r] = TY_VEC_NOTVALID;
  }
  return 0;
}

/* Read the next batch of the source into x.batch: 0, 1 at the end, or -1. */
int pull_batch(fx_exec_t &x) {
  x.batch.cols.assign(x.plan.columns.size(), ty_chunk_vec_t{});
  x.batch.n = 0;
  x.batch.dead = nullptr;
  const int rc = x.src.next(x.src.ctx, FX_BATCH_MAX, x.batch);
  if (rc < 0 && FX_OK == fx_errnum())
    fx_set_error(FX_ERR_SOURCE, "the source failed");
  if (0 != rc)
    return rc;
  if (0 == x.batch.n || x.batch.n > FX_BATCH_MAX ||
      x.batch.cols.size() != x.plan.columns.size())
    return fx_set_error(FX_ERR_INVALID, "the source gave a bad batch");
  return 0;
}

/* Make the rows of the batch: live bytes, columns, and the filter. Return
 * 0, or -1 with the error set. */
int prepare_batch(fx_exec_t &x) {
  if (x.batch.dead) {
    for (uint32_t r = 0; r < x.batch.n; ++r)
      x.live[r] = x.batch.dead[r] ? TY_VEC_NOTVALID : 0;
  } else {
    memset(x.live.data(), 0, x.batch.n);
  }
  for (size_t c = 0; c < x.cols.size(); ++c) {
    if (x.cols[c].used && 0 != load_column(x, static_cast<int32_t>(c)))
      return -1;
  }
  if (x.run && 0 != run_filter(x))
    return -1;
  return 0;
}

/* A 64-bit hash of n bytes. */
uint64_t hash_bytes(const uint8_t *p, uint32_t n) {
  uint64_t h = 0x9e3779b97f4a7c15ull ^ n;
  for (; n >= 8; p += 8, n -= 8) {
    uint64_t w;
    memcpy(&w, p, 8);
    h = (h ^ w) * 0xff51afd7ed558ccdull;
    h ^= h >> 32;
  }
  uint64_t w = 0;
  memcpy(&w, p, n);
  h = (h ^ w) * 0xc4ceb9fe1a85ec53ull;
  return h ^ (h >> 29);
}

/* Double the slots of the group table, and put every group in again. */
void grow_slots(group_table_t &g) {
  const size_t cap = g.slots.size() * 2;
  g.slots.assign(cap, 0);
  for (uint32_t k = 0; k < g.n; ++k) {
    size_t i = g.hashes[k] & (cap - 1);
    while (g.slots[i])
      i = (i + 1) & (cap - 1);
    g.slots[i] = k + 1;
  }
}

/* The group of the key (key_w bytes) of hash h: found, or made. */
uint32_t find_group(group_table_t &g, const uint8_t *key, uint64_t h) {
  size_t mask = g.slots.size() - 1;
  size_t i = h & mask;
  for (; g.slots[i]; i = (i + 1) & mask) {
    const uint32_t k = g.slots[i] - 1;
    if (g.hashes[k] == h &&
        0 == memcmp(g.keys.data() + static_cast<size_t>(k) * g.key_w, key,
                    g.key_w))
      return k;
  }
  const uint32_t k = g.n++;
  g.keys.insert(g.keys.end(), key, key + g.key_w);
  g.hashes.push_back(h);
  g.slots[i] = k + 1;
  // At most half full, so a probe ends.
  if (static_cast<size_t>(g.n) * 2 > g.slots.size())
    grow_slots(g);
  return k;
}

/* Put each live row of the batch in its group: x.gid, and a cell in each
 * aggregate for a new group. */
void assign_groups(fx_exec_t &x) {
  const std::vector<int32_t> &kc = x.plan.group_cols;
  group_table_t &g = x.groups;
  uint8_t *key = x.key_buf.data();
  for (uint32_t r = 0; r < x.batch.n; ++r) {
    if (x.live[r]) {
      x.gid[r] = 0;
      continue;
    }
    uint32_t off = 0;
    for (int32_t c : kc) {
      const uint32_t w = fx_type_width(x.plan.columns[c]);
      const column_t &col = x.cols[c];
      // NULLs are rare: a column without flags is the quick case.
      const bool null = col.flags && (col.flags[r] & TY_VEC_SKIP);
      key[off] = null;
      if (null)
        memset(key + off + 1, 0, w);
      else
        memcpy(key + off + 1, static_cast<const uint8_t *>(col.values) + r * w,
               w);
      off += 1 + w;
    }
    x.gid[r] = find_group(g, key, hash_bytes(key, g.key_w));
  }
  for (agg_state_t &s : x.aggs)
    s.cells.resize(g.n);
}

/* The bytes the groups take: the check against plan.memory_limit. */
uint64_t group_bytes(const fx_exec_t &x) {
  const group_table_t &g = x.groups;
  return g.keys.capacity() + g.hashes.capacity() * sizeof(uint64_t) +
         g.slots.capacity() * sizeof(uint32_t) +
         static_cast<uint64_t>(x.aggs.size()) * g.n * sizeof(cell_t);
}

/* Add the batch's rows to each aggregate. */
int aggregate_batch(fx_exec_t &x) {
  if (x.grouped)
    assign_groups(x);
  const uint32_t *gid = x.grouped ? x.gid.data() : nullptr;
  for (agg_state_t &s : x.aggs) {
    if (FX_AGG_COUNT_STAR == s.agg.kind) {
      if (!gid) {
        s.cells[0].count += count_live(x.live.data(), x.batch.n);
      } else {
        // A row not live has no cell, perhaps: the group table may be empty.
        for (uint32_t r = 0; r < x.batch.n; ++r) {
          if (0 == x.live[r])
            ++s.cells[gid[r]].count;
        }
      }
      continue;
    }
    const uint8_t *m = merge_flags(x, s.agg.col);
    if (FX_AGG_COUNT == s.agg.kind) {
      if (!gid) {
        s.cells[0].count += count_live(m, x.batch.n);
      } else {
        for (uint32_t r = 0; r < x.batch.n; ++r) {
          if (0 == m[r])
            ++s.cells[gid[r]].count;
        }
      }
      continue;
    }
    if (0 != accumulate_type(s, s.in_type, x.batch.n, x.cols[s.agg.col].values,
                             m, gid))
      return -1;
  }
  if (x.grouped && group_bytes(x) > x.plan.memory_limit)
    return fx_set_error(FX_ERR_LIMIT, "the groups outgrew the memory limit");
  return 0;
}

/* Write the result of aggregate s for the cell c into out, and its flag. */
void write_cell(const agg_state_t &s, const cell_t &c, uint8_t *out,
                uint8_t &flag) {
  // No row gives a null, but for the counts.
  const bool is_count =
      FX_AGG_COUNT_STAR == s.agg.kind || FX_AGG_COUNT == s.agg.kind;
  flag = !is_count && 0 == c.count ? TY_VEC_NULL : 0;
  if (is_count) {
    memcpy(out, &c.count, sizeof(c.count));
    return;
  }
  switch (s.out_type) {
  case TY_EVAL_I16: {
    const int16_t v = static_cast<int16_t>(c.i);
    memcpy(out, &v, sizeof(v));
    break;
  }
  case TY_EVAL_I32: {
    const int32_t v = static_cast<int32_t>(c.i);
    memcpy(out, &v, sizeof(v));
    break;
  }
  case TY_EVAL_I64:
    memcpy(out, &c.i, sizeof(c.i));
    break;
  case TY_EVAL_F32: {
    const float v = static_cast<float>(c.d);
    memcpy(out, &v, sizeof(v));
    break;
  }
  case TY_EVAL_F64:
    memcpy(out, &c.d, sizeof(c.d));
    break;
  case TY_EVAL_BOOL:
    break;
  }
}

/* Write the aggregates' results as one row into the output buffers. */
void finish_aggregates(fx_exec_t &x) {
  for (size_t k = 0; k < x.aggs.size(); ++k)
    write_cell(x.aggs[k], x.aggs[k].cells[0], x.out_values[k].data(),
               x.out_flags[k][0]);
}

/* Write the groups from emit_next on, at most FX_BATCH_MAX, as rows of the
 * output buffers: the keys, then the aggregates. Return their number. */
uint32_t emit_groups(fx_exec_t &x) {
  const group_table_t &g = x.groups;
  const uint32_t from = x.emit_next;
  const uint32_t to = std::min<uint64_t>(g.n, uint64_t{from} + FX_BATCH_MAX);
  const size_t nk = x.plan.group_cols.size();
  for (uint32_t k = from; k < to; ++k) {
    const uint32_t j = k - from;
    const uint8_t *key = g.keys.data() + static_cast<size_t>(k) * g.key_w;
    for (size_t c = 0; c < nk; ++c) {
      const uint32_t w = fx_type_width(x.out_types[c]);
      memcpy(x.out_values[c].data() + static_cast<size_t>(j) * w, key + 1, w);
      x.out_flags[c][j] = key[0] ? TY_VEC_NULL : 0;
      key += 1 + w;
    }
    for (size_t a = 0; a < x.aggs.size(); ++a) {
      const uint32_t w = fx_type_width(x.aggs[a].out_type);
      write_cell(x.aggs[a], x.aggs[a].cells[k],
                 x.out_values[nk + a].data() + static_cast<size_t>(j) * w,
                 x.out_flags[nk + a][j]);
    }
  }
  x.emit_next = to;
  return to - from;
}

/* Copy the rows that pass into the output buffers, one column a plan's
 * out_cols entry. Return their number. */
uint32_t gather_rows(fx_exec_t &x) {
  uint32_t kept = 0;
  for (size_t k = 0; k < x.plan.out_cols.size(); ++k) {
    const int32_t c = x.plan.out_cols[k];
    const uint32_t w = fx_type_width(x.out_types[k]);
    memcpy(x.out_values[k].data(), x.cols[c].values,
           static_cast<size_t>(w) * x.batch.n);
    uint8_t *flags = x.out_flags[k].data();
    memcpy(flags, merge_flags(x, c), x.batch.n);
    kept =
        squeeze_type(x.out_types[k], x.batch.n, flags, x.out_values[k].data());
  }
  return kept;
}

/* Fill r from the output buffers: n rows of each column. */
void fill_result(const fx_exec_t &x, uint32_t n, fx_result_t &r) {
  r.n = n;
  r.cols.clear();
  for (size_t k = 0; k < x.out_types.size(); ++k)
    r.cols.push_back(
        {x.out_types[k], x.out_values[k].data(), x.out_flags[k].data()});
}

/* Run the pipeline to the end for an aggregate's one row. */
int next_aggregate(fx_exec_t &x, fx_result_t &r) {
  if (x.done)
    return 1;
  for (;;) {
    const int rc = pull_batch(x);
    if (rc < 0)
      return -1;
    if (rc > 0)
      break;
    if (0 != prepare_batch(x) || 0 != aggregate_batch(x))
      return -1;
  }
  x.source_done = true;
  x.done = true;
  finish_aggregates(x);
  fill_result(x, 1, r);
  return 0;
}

/* Run the pipeline to the end, once, and then give the groups, a batch at a
 * time. */
int next_groups(fx_exec_t &x, fx_result_t &r) {
  while (!x.done) {
    const int rc = pull_batch(x);
    if (rc < 0)
      return -1;
    if (rc > 0)
      break;
    if (0 != prepare_batch(x) || 0 != aggregate_batch(x))
      return -1;
  }
  x.source_done = true;
  x.done = true;
  const uint32_t n = emit_groups(x);
  if (0 == n)
    return 1;
  fill_result(x, n, r);
  return 0;
}

/* Run the pipeline to its next batch that has a row, for a plan of columns. */
int next_rows(fx_exec_t &x, fx_result_t &r) {
  while (!x.source_done) {
    const int rc = pull_batch(x);
    if (rc < 0)
      return -1;
    if (rc > 0) {
      x.source_done = true;
      break;
    }
    if (0 != prepare_batch(x))
      return -1;
    const uint32_t kept = gather_rows(x);
    if (0 == kept)
      continue;
    fill_result(x, kept, r);
    return 0;
  }
  return 1;
}

/* Compile the plan's filter, and check it against the plan's columns. */
int compile_filter(fx_exec_t &x) {
  const fx_plan_t &plan = x.plan;
  if (plan.filter.empty())
    return 0;
  if (0 != ty_prog_compile(plan.filter.data(), plan.filter.size(), &x.prog)) {
    // ty's text is "line:col: why".
    return fx_set_error(FX_ERR_INVALID, ty_errmsg());
  }
  if (ty_prog_nparams(x.prog) != plan.filter_cols.size())
    return fx_set_error(FX_ERR_INVALID,
                        "the filter's parameters and its columns differ");
  for (size_t k = 0; k < plan.filter_cols.size(); ++k) {
    const ty_eval_slot_t p = ty_prog_param(x.prog, k);
    if (!p.vec || p.type != plan.columns[plan.filter_cols[k]])
      return fx_set_error(FX_ERR_INVALID,
                          "a filter's parameter is not a vector of its "
                          "column's type");
  }
  const ty_eval_slot_t res = ty_prog_result(x.prog);
  if (!res.vec || TY_EVAL_BOOL != res.type)
    return fx_set_error(FX_ERR_INVALID, "the filter is not a bool vector");
  if (0 != ty_run_new(x.prog, FX_BATCH_MAX, &x.run))
    return fx_error_from_ty();
  return 0;
}

/* Make the working state for the plan: its columns, aggregates and buffers. */
int setup(fx_exec_t &x) {
  const fx_plan_t &plan = x.plan;
  x.cols.resize(plan.columns.size());
  for (int32_t c : plan.filter_cols)
    x.cols[c].used = true;
  for (int32_t c : plan.out_cols)
    x.cols[c].used = true;
  for (int32_t c : plan.group_cols)
    x.cols[c].used = true;
  for (const fx_agg_t &agg : plan.aggs) {
    if (FX_AGG_COUNT_STAR != agg.kind)
      x.cols[agg.col].used = true;
  }
  for (column_t &col : x.cols) {
    if (col.used)
      col.merged.resize(FX_BATCH_MAX);
  }
  x.live.resize(FX_BATCH_MAX);
  if (0 != fx_result_types(plan, x.out_types))
    return -1;
  for (const fx_agg_t &agg : plan.aggs) {
    agg_state_t s;
    s.agg = agg;
    s.in_type =
        FX_AGG_COUNT_STAR == agg.kind ? TY_EVAL_I64 : plan.columns[agg.col];
    s.out_type = x.out_types[plan.group_cols.size() + x.aggs.size()];
    // With no keys the one group is there from the start, so that an empty
    // input gives its row.
    if (plan.group_cols.empty())
      s.cells.resize(1);
    x.aggs.push_back(s);
  }
  x.grouped = !plan.group_cols.empty();
  if (x.grouped) {
    group_table_t &g = x.groups;
    for (int32_t c : plan.group_cols)
      g.key_w += 1 + fx_type_width(plan.columns[c]);
    g.slots.assign(1024, 0);
    x.gid.resize(FX_BATCH_MAX);
    x.key_buf.resize(g.key_w);
  }
  // An aggregate's result is one row; a column's or a group's, a batch of
  // them.
  const uint32_t rows = plan.aggs.empty() || x.grouped ? FX_BATCH_MAX : 1;
  for (fx_type_t type : x.out_types) {
    x.out_values.emplace_back(static_cast<size_t>(fx_type_width(type)) * rows);
    x.out_flags.emplace_back(rows);
  }
  return compile_filter(x);
}

} // namespace

/* Check plan, and make an execution over src. */
int fx_open(const fx_plan_t &plan, const fx_source_t &src, fx_exec_t *&out) {
  fx_exec_t *x = nullptr;
  try {
    // The execution owns the source from here: its destructor closes it.
    x = new fx_exec_t{};
    x->src = src;
    if (0 != fx_plan_check(plan)) {
      delete x;
      return -1;
    }
    x->plan = plan;
    if (0 != setup(*x)) {
      delete x;
      return -1;
    }
    out = x;
    return 0;
  } catch (...) {
    // The source is fx's even when there was no room to make the execution.
    if (x)
      delete x;
    else if (src.close)
      src.close(src.ctx);
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  }
}

/* The next batch of results. */
int fx_next(fx_exec_t *exec, fx_result_t &r) {
  if (nullptr == exec || exec->failed)
    return fx_set_error(FX_ERR_INVALID, "an execution that failed or is gone");
  try {
    const int rc = exec->grouped        ? next_groups(*exec, r)
                   : exec->aggs.empty() ? next_rows(*exec, r)
                                        : next_aggregate(*exec, r);
    if (rc < 0)
      exec->failed = true;
    return rc;
  } catch (...) {
    exec->failed = true;
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  }
}

/* Free an execution and close its source. */
void fx_close(fx_exec_t *exec) { delete exec; }
