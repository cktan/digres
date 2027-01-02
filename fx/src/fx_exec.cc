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
#include <limits>
#include <memory>
#include <new>
#include <type_traits>

#include "fx.h"
#include "fx_group.h"
#include "fx_internal.h"
#include "fx_spill.h"
#include "ty_float.h"

/* Check plan, and make an execution over src, level spills deep. */
static int open_level(const fx_plan_t &plan, const fx_source_t &src, int level,
                      fx_exec_t *&out);

namespace {

/* The state of one aggregate. With no keys its one cell is here; with
 * keys each group has a cell of its own in its row. */
struct agg_state_t {
  fx_agg_t agg;
  fx_type_t in_type;  /* the column's */
  fx_type_t out_type; /* the result's */
  cell_t cell = {};
};

/* An allocator whose blocks start on 16 bytes: a d128 value is read through
 * ty_int128_t, which wants that, and a byte vector's block has no promise. */
template <class T> struct align16_alloc_t {
  using value_type = T;
  align16_alloc_t() = default;
  template <class U> align16_alloc_t(const align16_alloc_t<U> &) {}
  T *allocate(size_t n) {
    return static_cast<T *>(
        ::operator new(n * sizeof(T), std::align_val_t(16)));
  }
  void deallocate(T *p, size_t) { ::operator delete(p, std::align_val_t(16)); }
  template <class U> bool operator==(const align16_alloc_t<U> &) const {
    return true;
  }
};

/* One column a plan uses, in the batch being run. */
struct column_t {
  bool used = false;
  const void *values = nullptr;   /* flat, n rows, this batch */
  const uint8_t *flags = nullptr; /* the column's own, or nullptr */
  std::vector<uint8_t, align16_alloc_t<uint8_t>> flat; /* a dictionary's rows */
  std::vector<uint8_t> merged; /* live and flags together */
  uint64_t merged_at = 0;      /* the live_gen that merged is of */
};

} // namespace

struct fx_exec_t {
  fx_plan_t plan;
  fx_source_t src;
  bool failed = false;
  bool source_done = false;
  bool done = false; /* every row is in: an aggregate's row is ready */
  bool grouped = false;
  fx_stats_t stats;       /* but for the spill's, which are in sp_reg */
  fx_as_source_t given;   /* of fx_exec_source */
  uint64_t emit_next = 0; /* the next group to give */
  fx_group_table_t groups;
  std::vector<uint32_t> sel;   /* the live rows of a batch */
  std::vector<uint8_t *> addr; /* the row of the group of each */
  std::vector<fx_key_col_t> key_cols;
  ty_prog_t *prog = nullptr;
  ty_run_t *run = nullptr;
  std::vector<ty_prog_t *> calc_prog; /* the calcs' programs and runs */
  std::vector<ty_run_t *> calc_run;
  std::vector<fx_type_t> types; /* of every column: the source's, the calcs' */
  fx_batch_t batch;
  std::vector<column_t> cols;
  std::vector<uint8_t> live;
  uint64_t live_gen = 0;      /* counts the changes of live */
  std::vector<ty_arg_t> args; /* of the program being run */
  std::vector<agg_state_t> aggs;
  std::vector<std::vector<uint8_t, align16_alloc_t<uint8_t>>>
      out_values; /* a column's, or an aggregate's */
  std::vector<std::vector<uint8_t>> out_flags;
  std::vector<fx_type_t> out_types;

  /* The spill (SPILL_PLAN.md). level is how many spills deep this
   * execution is: 0 for the plan's own source. The spilled columns are
   * the keys and the aggregates' columns, each once. */
  int level = 0;
  std::vector<int32_t> sp_cols; /* the plan's column of each */
  std::vector<int32_t> sp_pos;  /* a plan column's place in sp_cols, or -1 */
  fx_spill_layout_t sp_layout;
  /* The files of this execution and its children: made at the first spill,
   * and declared before the writer, which uses it, and so outlives it. */
  std::shared_ptr<fx_spill_registry_t> sp_reg;
  fx_spill_writer_t sp_writer;
  bool sp_started = false;
  std::vector<const void *> sp_values;
  std::vector<const uint8_t *> sp_flags;
  std::vector<uint32_t> miss; /* the rows of a batch with no group */
  bool table_freed = false;
  uint32_t next_bucket = 0; /* the next file to run a child on */
  fx_exec_t *child = nullptr;

  /* Free the child, the program and its run, and close the source. */
  ~fx_exec_t() {
    delete child;
    for (ty_run_t *r : calc_run)
      ty_run_free(r);
    for (ty_prog_t *p : calc_prog)
      ty_prog_free(p);
    ty_run_free(run);
    ty_prog_free(prog);
    if (src.close)
      src.close(src.ctx);
  }
};

namespace {

/* A decimal column's value as a type of its own, so that the aggregates tell
 * a d64 from an int8 and keep the sum in 128 bits. */
struct d64_v {
  int64_t v;
};
struct d128_v {
  ty_int128_t v;
};

/* Add the decimal v to the cell c of an aggregate of kind: a sum in 128 bits,
 * or a min or a max.
 * A d128's sum can pass 128 bits, and come back: its cell's count is not a
 * number of rows. It is 0 before any row, and then 2 * carry + 1, where the
 * sum is carry * 2^128 plus the 128 bits (dg issue 101). write_cell() tests
 * the 36 digits, on the final sum. */
template <class T> inline int add_decimal(fx_agg_kind_t kind, cell_t &c, T d) {
  const ty_int128_t v = d.v;
  switch (kind) {
  case FX_AGG_SUM: {
    ty_int128_t s = cell_wide(c);
    if constexpr (std::is_same_v<T, d128_v>) {
      if (__builtin_add_overflow(s, v, &s))
        c.count += v < 0 ? -2 : 2;
      c.count |= 1;
      set_cell_wide(c, s);
      return 0;
    } else {
      // Under 2^63 rows of 17 digits cannot reach 128 bits.
      s += v;
    }
    set_cell_wide(c, s);
    break;
  }
  case FX_AGG_MIN:
  case FX_AGG_MAX: {
    const ty_int128_t cur = cell_wide(c);
    if (0 == c.count || (FX_AGG_MIN == kind ? v < cur : v > cur))
      set_cell_wide(c, v);
    break;
  }
  default:
    break;
  }
  ++c.count;
  return 0;
}
inline int add_value(fx_agg_kind_t kind, cell_t &c, d64_v v) {
  return add_decimal(kind, c, v);
}
inline int add_value(fx_agg_kind_t kind, cell_t &c, d128_v v) {
  return add_decimal(kind, c, v);
}

/* Add the value v to the cell c of an aggregate of kind. Returns 0, or -1
 * with the error set, for a sum past an int8. */
template <class T> inline int add_value(fx_agg_kind_t kind, cell_t &c, T v) {
  constexpr bool is_float = std::is_floating_point_v<T>;
  switch (kind) {
  case FX_AGG_SUM:
    if (__builtin_add_overflow(c.i, static_cast<int64_t>(v), &c.i)) {
      // The sum of integers fits an int8 or it is an error, as in
      // PostgreSQL.
      ty_err_range();
      return fx_error_from_ty();
    }
    break;
  case FX_AGG_MIN:
  case FX_AGG_MAX: {
    const bool first = 0 == c.count;
    if constexpr (std::is_same_v<T, float>) {
      // The winner stays a float, its bits in c.i: widened to a double and
      // narrowed back, a signaling NaN would come out quiet.
      float cur;
      memcpy(&cur, &c.i, sizeof(cur));
      const float x = v;
      const float win = first                ? x
                        : FX_AGG_MIN == kind ? ty_fp32_smaller(cur, x)
                                             : ty_fp32_larger(cur, x);
      c.i = 0;
      memcpy(&c.i, &win, sizeof(win));
    } else if constexpr (is_float) {
      // ty's smaller and larger are PostgreSQL's transition functions: NaN
      // is above every number, and on a tie the later value wins, so that
      // -0.0 and 0.0 follow the rows' order.
      const double cur = c.d, x = v;
      c.d = first                ? x
            : FX_AGG_MIN == kind ? ty_fp64_smaller(cur, x)
                                 : ty_fp64_larger(cur, x);
    } else {
      const int64_t cur = c.i, x = v;
      const bool take = FX_AGG_MIN == kind ? x < cur : x > cur;
      if (first || take)
        c.i = x;
    }
    break;
  }
  default:
    break;
  }
  ++c.count;
  return 0;
}

/* The number of rows of a batch whose state byte is 0. */
uint32_t count_live(const uint8_t *live, uint32_t n) {
  uint32_t k = 0;
  for (uint32_t r = 0; r < n; ++r)
    k += 0 == live[r];
  return k;
}

/* Add the rows of one batch, where m[i] is 0, to the one cell c of an
 * aggregate of KIND. The kind is a constant and the cell a local, so a row has
 * no test of the one and no store to the other. Returns 0, or -1 with the
 * error set, for a sum past an int8. */
template <fx_agg_kind_t KIND, class T>
int add_rows(cell_t &c, uint32_t n, const T *v, const uint8_t *m) {
  cell_t local = c;
  for (uint32_t r = 0; r < n; ++r) {
    if (0 == m[r] && 0 != add_value(KIND, local, v[r]))
      return -1;
  }
  c = local;
  return 0;
}

/* Add the rows of one batch, where m[i] is 0, to the one cell of a min or a
 * max of floats or decimals. */
template <class T>
int accumulate(agg_state_t &s, uint32_t n, const T *v, const uint8_t *m) {
  return FX_AGG_MIN == s.agg.kind ? add_rows<FX_AGG_MIN>(s.cell, n, v, m)
                                  : add_rows<FX_AGG_MAX>(s.cell, n, v, m);
}

/* x if m, a row's flags, is 0, and else none. It is bit operations, as gcc
 * makes a branch of a condition here, and then no vector instructions. */
template <class T> inline T value_or(T x, uint8_t m, T none) {
  const T skip = static_cast<T>(-static_cast<T>(0 != m));
  return static_cast<T>((x & ~skip) | (none & skip));
}

} // namespace

/* Add one batch to a sum of integers, on vector instructions: a row that is
 * not counted adds 0. */
template <class T>
int fx_sum_ints(cell_t &c, uint32_t n, const T *v, const uint8_t *m) {
  // The batch's own sum is at most far from 0: under 2^63, as n is under 2^32.
  // With the cell this near to an end of an int8, the sum may pass the end and
  // come back within the batch: test each row.
  constexpr int64_t low = std::numeric_limits<int64_t>::min();
  constexpr int64_t high = std::numeric_limits<int64_t>::max();
  const int64_t far = -int64_t(std::numeric_limits<T>::min()) * n;
  if (c.i < low + far || c.i > high - far)
    return add_rows<FX_AGG_SUM>(c, n, v, m);
  int64_t sum = 0;
  for (uint32_t r = 0; r < n; ++r)
    sum += value_or<T>(v[r], m[r], 0);
  c.i += sum;
  c.count += count_live(m, n);
  return 0;
}
template int fx_sum_ints(cell_t &, uint32_t, const int16_t *, const uint8_t *);
template int fx_sum_ints(cell_t &, uint32_t, const int32_t *, const uint8_t *);

namespace {

/* Add the rows of one batch, where m[i] is 0, to the one cell of a min or a
 * max of integers, on vector instructions: a row that is not counted gives a
 * value that changes nothing, and the cell takes the result of the batch at
 * the end. */
template <class T>
void least_or_most(agg_state_t &s, uint32_t n, const T *v, const uint8_t *m) {
  const uint32_t rows = count_live(m, n);
  if (0 == rows)
    return;
  const bool is_min = FX_AGG_MIN == s.agg.kind;
  T best =
      is_min ? std::numeric_limits<T>::max() : std::numeric_limits<T>::min();
  const T none = best;
  if (is_min) {
    for (uint32_t r = 0; r < n; ++r)
      best = std::min(best, value_or(v[r], m[r], none));
  } else {
    for (uint32_t r = 0; r < n; ++r)
      best = std::max(best, value_or(v[r], m[r], none));
  }
  add_value(s.agg.kind, s.cell, best);
  s.cell.count += rows - 1; /* add_value() counted one */
}

/* Add the rows of one batch, where m[i] is 0, to the one cell of a sum, a min
 * or a max of integers. Returns 0, or -1 with the error set. */
template <class T>
int accumulate_ints(agg_state_t &s, uint32_t n, const T *v, const uint8_t *m) {
  if constexpr (sizeof(T) < sizeof(int64_t)) { /* no plan sums an int8 */
    if (FX_AGG_SUM == s.agg.kind)
      return fx_sum_ints(s.cell, n, v, m);
  }
  least_or_most(s, n, v, m);
  return 0;
}

/* Add the live rows sel[0..m) of one batch, whose column has flags, to the
 * cell k of each row's group. */
template <class T>
int accumulate_rows(const fx_group_table_t &g, size_t k, fx_agg_kind_t kind,
                    const T *v, const uint8_t *flags, const uint32_t *sel,
                    uint32_t m, uint8_t *const *addr) {
  for (uint32_t i = 0; i < m; ++i) {
    const uint32_t r = sel[i];
    if (flags && (flags[r] & TY_VEC_SKIP))
      continue;
    if (0 != add_value(kind, *g.cell(addr[i], k), v[r]))
      return -1;
  }
  return 0;
}

/* The rest of gather() from row r on, whose code is out of range: a dead row's
 * code may be, and gives zero bytes. It is apart, and not inlined, to keep
 * gather()'s loop as fast as with no dead row. */
template <class W>
[[gnu::noinline]] int gather_dead(uint32_t r, uint32_t n, const uint16_t *codes,
                                  uint32_t dict_n, const W *d,
                                  const uint8_t *dead, W *o) {
  for (; r < n; ++r) {
    if (codes[r] < dict_n)
      memcpy(&o[r], &d[codes[r]], sizeof(W));
    else if (dead && dead[r])
      memset(&o[r], 0, sizeof(W));
    else
      return fx_set_error(FX_ERR_INVALID, "a dictionary code is out of range");
  }
  return 0;
}

/* Gather a dictionary's rows into flat values of width w. The dictionary
 * is read with memcpy: ty_chunk_vec_t gives its values 8 bytes, not w.
 * dead is the batch's, or nullptr. */
template <class W>
int gather(uint32_t n, const uint16_t *codes, uint32_t dict_n, const void *dict,
           const uint8_t *dead, void *out) {
  const W *d = static_cast<const W *>(dict);
  W *o = static_cast<W *>(out);
  for (uint32_t r = 0; r < n; ++r) {
    if (codes[r] >= dict_n)
      return gather_dead(r, n, codes, dict_n, d, dead, o);
    memcpy(&o[r], &d[codes[r]], sizeof(W));
  }
  return 0;
}

/* Add one batch's rows, where m is 0, of a column of type to an aggregate's
 * one cell. */
int accumulate_type(agg_state_t &s, fx_type_t type, uint32_t n,
                    const void *values, const uint8_t *m) {
  switch (type) {
  case TY_EVAL_I16:
    return accumulate_ints(s, n, static_cast<const int16_t *>(values), m);
  case TY_EVAL_I32:
    return accumulate_ints(s, n, static_cast<const int32_t *>(values), m);
  case TY_EVAL_I64:
    return accumulate_ints(s, n, static_cast<const int64_t *>(values), m);
  case TY_EVAL_F32:
    return accumulate(s, n, static_cast<const float *>(values), m);
  case TY_EVAL_F64:
    return accumulate(s, n, static_cast<const double *>(values), m);
  case TY_EVAL_D64:
    if (FX_AGG_SUM == s.agg.kind) {
      // The batch's sum in one call, on vector instructions: m has no bit but
      // NOTVALID and NULL, the rows not counted.
      ty_int128_t total = cell_wide(s.cell);
      uint64_t rows = 0;
      tyvec_dec64_sum(n, m, static_cast<const int64_t *>(values), &total,
                      &rows);
      set_cell_wide(s.cell, total);
      s.cell.count += static_cast<int64_t>(rows);
      return 0;
    }
    return accumulate(s, n, static_cast<const d64_v *>(values), m);
  case TY_EVAL_D128:
    if (FX_AGG_SUM == s.agg.kind) {
      ty_int128_t total = cell_wide(s.cell);
      int64_t carry = 0;
      uint64_t rows = 0;
      tyvec_dec128_sum(n, m, static_cast<const ty_int128_t *>(values), &total,
                       &carry, &rows);
      set_cell_wide(s.cell, total);
      if (rows > 0)
        s.cell.count |= 1;
      s.cell.count += 2 * carry;
      return 0;
    }
    return accumulate(s, n, static_cast<const d128_v *>(values), m);
  case TY_EVAL_BOOL:
    break;
  }
  return fx_set_error(FX_ERR_UNSUPPORTED, "an aggregate of a bool");
}

/* List the live rows of the batch in x.sel, in their order. Return their
 * number. It writes each row, and keeps it if it is live: a branch on that
 * would be mispredicted often. */
uint32_t list_live(fx_exec_t &x) {
  const uint8_t *live = x.live.data();
  uint32_t *sel = x.sel.data();
  const uint32_t n = x.batch.n;
  uint32_t m = 0;
  for (uint32_t r = 0; r < n; ++r) {
    sel[m] = r;
    m += 0 == live[r];
  }
  return m;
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
    if (TY_EVAL_D128 == x.types[c] &&
        0 != (reinterpret_cast<uintptr_t>(vec.values) & 15)) {
      // 128-bit values are read through ty_int128_t, which wants 16 bytes.
      col.flat.resize(static_cast<size_t>(16) * x.batch.n);
      memcpy(col.flat.data(), vec.values, col.flat.size());
      col.values = col.flat.data();
    }
    return 0;
  }
  if (nullptr == vec.codes)
    return fx_set_error(FX_ERR_INVALID, "a dictionary has no codes");
  const uint32_t w = fx_type_width(x.types[c]);
  col.flat.resize(static_cast<size_t>(w) * x.batch.n);
  int rc = 0;
  switch (w) {
  case 1:
    rc = gather<uint8_t>(x.batch.n, vec.codes, vec.dict_n, vec.values,
                         x.batch.dead, col.flat.data());
    break;
  case 2:
    rc = gather<uint16_t>(x.batch.n, vec.codes, vec.dict_n, vec.values,
                          x.batch.dead, col.flat.data());
    break;
  case 4:
    rc = gather<uint32_t>(x.batch.n, vec.codes, vec.dict_n, vec.values,
                          x.batch.dead, col.flat.data());
    break;
  case 16:
    rc = gather<ty_int128_t>(x.batch.n, vec.codes, vec.dict_n, vec.values,
                             x.batch.dead, col.flat.data());
    break;
  default:
    rc = gather<uint64_t>(x.batch.n, vec.codes, vec.dict_n, vec.values,
                          x.batch.dead, col.flat.data());
    break;
  }
  col.values = col.flat.data();
  return rc;
}

/* Column c's merged flags: its own, and NOTVALID where a row is out. They are
 * made once for each state of live. */
const uint8_t *merge_flags(fx_exec_t &x, int32_t c) {
  column_t &col = x.cols[c];
  if (col.merged_at == x.live_gen)
    return col.merged.data();
  col.merged_at = x.live_gen;
  memcpy(col.merged.data(), x.live.data(), x.batch.n);
  if (col.flags)
    ty_bitor_vec(x.batch.n, col.merged.data(), col.flags, nullptr);
  return col.merged.data();
}

/* Mark each row NOTVALID in live that a filter does not pass: pass has its
 * results, and flags their nulls, or is nullptr. Only true passes: false and
 * null are dropped. A row out of the pipeline stays out. No row has a branch,
 * so that the loops run on vector instructions. */
void drop_rows(uint32_t n, const uint8_t *pass, const uint8_t *flags,
               uint8_t *live) {
  if (nullptr == flags) {
    for (uint32_t r = 0; r < n; ++r)
      live[r] |= 0 == pass[r] ? TY_VEC_NOTVALID : 0;
    return;
  }
  for (uint32_t r = 0; r < n; ++r) {
    const bool is_null = 0 != (flags[r] & TY_VEC_SKIP);
    live[r] |= (0 == pass[r]) | is_null ? TY_VEC_NOTVALID : 0;
  }
}

/* Run the filter on the batch, of which nlive rows are live, and drop the
 * rows it does not pass. */
int run_filter(fx_exec_t &x, uint32_t nlive) {
  // A value that no column gives, such as a constant, carries no mark that a
  // row is dead, so ty would compute it for the dead rows too. With no row
  // live there is nothing to keep, and nothing that may fail.
  if (0 == nlive)
    return 0;
  const size_t np = x.plan.filter_cols.size();
  x.args.resize(np);
  for (size_t k = 0; k < np; ++k) {
    const int32_t c = x.plan.filter_cols[k];
    x.args[k] = {x.cols[c].values, merge_flags(x, c)};
  }
  ty_result_t res{};
  // A row not live is NOTVALID in the flags, so it is not computed and its
  // error is not raised.
  if (0 != ty_run(x.run, x.batch.n, x.args.data(), &res))
    return fx_error_from_ty();
  drop_rows(x.batch.n, static_cast<const uint8_t *>(res.values), res.flags,
            x.live.data());
  ++x.live_gen;
  x.stats.rows_removed += nlive - count_live(x.live.data(), x.batch.n);
  return 0;
}

/* Compute the calcs on the batch, for the rows that are live: a calc is a
 * column from here on. A calc nothing reads is not computed. */
int run_calcs(fx_exec_t &x) {
  const size_t nsrc = x.plan.columns.size();
  bool any_live = false, counted = false;
  for (size_t k = 0; k < x.plan.calcs.size(); ++k) {
    column_t &col = x.cols[nsrc + k];
    if (!col.used)
      continue;
    if (!counted) {
      any_live = count_live(x.live.data(), x.batch.n) > 0;
      counted = true;
    }
    if (!any_live) {
      // Nothing is live: no row is read, but the aggregates may still read
      // the vector's bytes, which are then zero.
      col.flat.assign(
          static_cast<size_t>(fx_type_width(x.types[nsrc + k])) * x.batch.n, 0);
      col.values = col.flat.data();
      col.flags = nullptr;
      continue;
    }
    const fx_calc_t &calc = x.plan.calcs[k];
    x.args.resize(calc.cols.size());
    for (size_t j = 0; j < calc.cols.size(); ++j) {
      const int32_t c = calc.cols[j];
      x.args[j] = {x.cols[c].values, merge_flags(x, c)};
    }
    ty_result_t res{};
    // A row not live is NOTVALID in the flags, so it is not computed and its
    // error is not raised.
    if (0 != ty_run(x.calc_run[k], x.batch.n, x.args.data(), &res))
      return fx_error_from_ty();
    // The run owns the result until its next run: this batch's.
    col.values = res.values;
    col.flags = res.flags;
  }
  return 0;
}

/* Read the next batch of the source into x.batch, unless the host stops the
 * plan: 0, 1 at the end, or -1. */
int pull_batch(fx_exec_t &x) {
  if (0 != fx_check_cancel(x.plan.cancel))
    return -1;
  x.batch.cols.assign(x.plan.columns.size(), ty_chunk_vec_t{});
  x.batch.n = 0;
  x.batch.dead = nullptr;
  // A source that fails and sets nothing must not show an older error.
  fx_set_error(FX_OK, "no error");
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
  uint32_t nlive = x.batch.n;
  ++x.live_gen;
  if (x.batch.dead) {
    memcpy(x.live.data(), x.batch.dead, x.batch.n);
    nlive = count_live(x.live.data(), x.batch.n);
  } else {
    memset(x.live.data(), 0, x.batch.n);
  }
  x.stats.rows_in += nlive;
  for (size_t c = 0; c < x.plan.columns.size(); ++c) {
    if (x.cols[c].used && 0 != load_column(x, static_cast<int32_t>(c)))
      return -1;
  }
  if (x.run && 0 != run_filter(x, nlive))
    return -1;
  return run_calcs(x);
}

/* Add the batch's rows to each aggregate's one cell. */
int aggregate_batch(fx_exec_t &x) {
  for (agg_state_t &s : x.aggs) {
    if (FX_AGG_COUNT_STAR == s.agg.kind) {
      s.cell.count += count_live(x.live.data(), x.batch.n);
      continue;
    }
    const uint8_t *m = merge_flags(x, s.agg.col);
    if (FX_AGG_COUNT == s.agg.kind) {
      s.cell.count += count_live(m, x.batch.n);
      continue;
    }
    if (0 !=
        accumulate_type(s, s.in_type, x.batch.n, x.cols[s.agg.col].values, m))
      return -1;
  }
  return 0;
}

/* Add one batch's live rows sel[0..m), each to the cell of its group in its
 * row at addr. */
int accumulate_group_type(const fx_exec_t &x, size_t k, uint32_t m) {
  const agg_state_t &s = x.aggs[k];
  const column_t &col = x.cols[s.agg.col];
  const uint32_t *sel = x.sel.data();
  uint8_t *const *addr = x.addr.data();
  switch (s.in_type) {
  case TY_EVAL_I16:
    return accumulate_rows(x.groups, k, s.agg.kind,
                           static_cast<const int16_t *>(col.values), col.flags,
                           sel, m, addr);
  case TY_EVAL_I32:
    return accumulate_rows(x.groups, k, s.agg.kind,
                           static_cast<const int32_t *>(col.values), col.flags,
                           sel, m, addr);
  case TY_EVAL_I64:
    return accumulate_rows(x.groups, k, s.agg.kind,
                           static_cast<const int64_t *>(col.values), col.flags,
                           sel, m, addr);
  case TY_EVAL_F32:
    return accumulate_rows(x.groups, k, s.agg.kind,
                           static_cast<const float *>(col.values), col.flags,
                           sel, m, addr);
  case TY_EVAL_F64:
    return accumulate_rows(x.groups, k, s.agg.kind,
                           static_cast<const double *>(col.values), col.flags,
                           sel, m, addr);
  case TY_EVAL_D64:
    return accumulate_rows(x.groups, k, s.agg.kind,
                           static_cast<const d64_v *>(col.values), col.flags,
                           sel, m, addr);
  case TY_EVAL_D128:
    return accumulate_rows(x.groups, k, s.agg.kind,
                           static_cast<const d128_v *>(col.values), col.flags,
                           sel, m, addr);
  case TY_EVAL_BOOL:
    break;
  }
  return fx_set_error(FX_ERR_UNSUPPORTED, "an aggregate of a bool");
}

/* Write the rows miss[0..nmiss) of the batch to their files. Returns 0, or
 * -1 with the error set: FX_ERR_LIMIT if the plan has no spill, or no level
 * is left. */
int spill_misses(fx_exec_t &x, uint32_t nmiss) {
  if (x.plan.spill.dir.empty())
    return fx_set_error(FX_ERR_LIMIT, "the groups outgrew the memory limit");
  if (x.level >= fx_spill_levels)
    return fx_set_error(FX_ERR_LIMIT,
                        "the groups need more levels of spill than fx has");
  if (!x.sp_started) {
    // The root makes the registry at its first spill, and a child has it.
    if ((!x.sp_reg && 0 != fx_spill_registry_open(x.plan.spill, x.sp_reg)) ||
        0 != x.sp_writer.init(x.sp_reg, x.sp_layout, x.level))
      return -1;
    x.sp_started = true;
  }
  for (size_t j = 0; j < x.sp_cols.size(); ++j) {
    x.sp_values[j] = x.cols[x.sp_cols[j]].values;
    x.sp_flags[j] = x.cols[x.sp_cols[j]].flags;
  }
  uint32_t buckets[FX_SPILL_PACK], rows[FX_SPILL_PACK];
  for (uint32_t i = 0; i < nmiss;) {
    uint32_t n = 0;
    for (; n < FX_SPILL_PACK && i < nmiss; ++n, ++i) {
      const uint32_t idx = x.miss[i];
      buckets[n] = fx_spill_bucket(x.groups.hash(idx));
      rows[n] = x.sel[idx];
    }
    if (0 != x.sp_writer.put_rows(buckets, x.sp_values.data(),
                                  x.sp_flags.data(), rows, n))
      return -1;
  }
  return 0;
}

/* Put each live row of the batch in its group, and add it to the group's
 * aggregates. */
int aggregate_groups(fx_exec_t &x) {
  uint32_t m = list_live(x);
  if (0 == m)
    return 0;
  for (size_t k = 0; k < x.plan.group_cols.size(); ++k) {
    const int32_t c = x.plan.group_cols[k];
    x.key_cols[k] = {x.types[c], x.cols[c].values, x.cols[c].flags};
  }
  uint32_t nmiss = 0;
  if (0 != x.groups.find_or_create(x.key_cols.data(), x.sel.data(), m,
                                   x.addr.data(), x.miss.data(), nmiss))
    return -1;
  if (nmiss > 0) {
    // The table is full, and these rows' groups are not in it: they go to
    // the files, and the others go on.
    if (0 != spill_misses(x, nmiss))
      return -1;
    uint32_t w = 0, mi = 0;
    for (uint32_t i = 0; i < m; ++i) {
      if (mi < nmiss && x.miss[mi] == i) {
        ++mi;
        continue;
      }
      x.sel[w] = x.sel[i];
      x.addr[w] = x.addr[i];
      ++w;
    }
    m = w;
    if (0 == m)
      return 0;
  }
  for (size_t k = 0; k < x.aggs.size(); ++k) {
    const agg_state_t &s = x.aggs[k];
    if (FX_AGG_COUNT_STAR == s.agg.kind) {
      for (uint32_t i = 0; i < m; ++i)
        ++x.groups.cell(x.addr[i], k)->count;
    } else if (FX_AGG_COUNT == s.agg.kind) {
      const uint8_t *f = x.cols[s.agg.col].flags;
      for (uint32_t i = 0; i < m; ++i) {
        if (!(f && (f[x.sel[i]] & TY_VEC_SKIP)))
          ++x.groups.cell(x.addr[i], k)->count;
      }
    } else if (0 != accumulate_group_type(x, k, m)) {
      return -1;
    }
  }
  return 0;
}

/* Write the result of aggregate s for the cell c into out, and its flag.
 * Returns 0, or -1 with the error set, for a d128 sum past 36 digits. */
int write_cell(const agg_state_t &s, const cell_t &c, uint8_t *out,
               uint8_t &flag) {
  // No row gives a null, but for the counts.
  const bool is_count =
      FX_AGG_COUNT_STAR == s.agg.kind || FX_AGG_COUNT == s.agg.kind;
  flag = !is_count && 0 == c.count ? TY_VEC_NULL : 0;
  if (is_count) {
    memcpy(out, &c.count, sizeof(c.count));
    return 0;
  }
  if (FX_AGG_SUM == s.agg.kind && TY_EVAL_D128 == s.in_type && 0 != c.count) {
    const ty_int128_t v = cell_wide(c);
    if (0 != (c.count >> 1) || v > TY_DEC128_MAX_VALUE ||
        v < -TY_DEC128_MAX_VALUE) {
      ty_err_range();
      return fx_error_from_ty();
    }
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
  case TY_EVAL_F32:
    // A float's min or max keeps the float's bits in c.i, low bytes.
    memcpy(out, &c.i, 4);
    break;
  case TY_EVAL_F64:
    memcpy(out, &c.d, sizeof(c.d));
    break;
  case TY_EVAL_D64: {
    const int64_t v = static_cast<int64_t>(cell_wide(c));
    memcpy(out, &v, sizeof(v));
    break;
  }
  case TY_EVAL_D128: {
    const ty_int128_t v = cell_wide(c);
    memcpy(out, &v, sizeof(v));
    break;
  }
  case TY_EVAL_BOOL:
    break;
  }
  return 0;
}

/* Write the aggregates' results as one row into the output buffers.
 * Returns 0, or -1 with the error set. */
int finish_aggregates(fx_exec_t &x) {
  for (size_t k = 0; k < x.aggs.size(); ++k) {
    if (0 != write_cell(x.aggs[k], x.aggs[k].cell, x.out_values[k].data(),
                        x.out_flags[k][0]))
      return -1;
  }
  return 0;
}

/* Write the groups from emit_next on, at most FX_BATCH_MAX, as rows of the
 * output buffers: the keys, then the aggregates. Return their number, or
 * -1 with the error set. */
int emit_groups(fx_exec_t &x) {
  const fx_group_table_t &g = x.groups;
  const uint64_t from = x.emit_next;
  if (from >= g.count())
    return 0;
  const uint64_t to = std::min<uint64_t>(g.count(), from + FX_BATCH_MAX);
  const size_t nk = x.plan.group_cols.size();
  for (uint64_t k = from; k < to; ++k) {
    const uint32_t j = static_cast<uint32_t>(k - from);
    const uint8_t *row = g.row_at(k);
    for (size_t c = 0; c < nk; ++c) {
      const uint32_t w = fx_type_width(x.out_types[c]);
      g.read_key(row, c, x.out_values[c].data() + static_cast<size_t>(j) * w,
                 x.out_flags[c][j]);
    }
    for (size_t a = 0; a < x.aggs.size(); ++a) {
      const uint32_t w = fx_type_width(x.aggs[a].out_type);
      if (0 !=
          write_cell(x.aggs[a], *g.cell(row, a),
                     x.out_values[nk + a].data() + static_cast<size_t>(j) * w,
                     x.out_flags[nk + a][j]))
        return -1;
    }
  }
  x.emit_next = to;
  return static_cast<int>(to - from);
}

/* Copy the values of width W of the rows sel[0..m) to the front of out. */
template <uint32_t W>
void pick(const void *values, const uint32_t *sel, uint32_t m, uint8_t *out) {
  const uint8_t *v = static_cast<const uint8_t *>(values);
  for (uint32_t i = 0; i < m; ++i)
    memcpy(out + static_cast<size_t>(i) * W,
           v + static_cast<size_t>(sel[i]) * W, W);
}

/* pick() for the width of a type. */
void pick_type(fx_type_t type, const void *values, const uint32_t *sel,
               uint32_t m, uint8_t *out) {
  switch (fx_type_width(type)) {
  case 1:
    return pick<1>(values, sel, m, out);
  case 2:
    return pick<2>(values, sel, m, out);
  case 4:
    return pick<4>(values, sel, m, out);
  case 8:
    return pick<8>(values, sel, m, out);
  case 16:
    return pick<16>(values, sel, m, out);
  }
}

/* Give the rows that pass in r, one column for each of the plan's out_cols.
 * Return their number; with none, r is as it was.
 * 1. No row passes: copy nothing.
 * 2. Every row passes: give the batch's own vectors, with no copy. They live
 *    until the source's next call, as the result does.
 * 3. Else list those rows once, and copy them alone. */
uint32_t gather_rows(fx_exec_t &x, fx_result_t &r) {
  const uint32_t n = x.batch.n;
  const uint32_t kept = count_live(x.live.data(), n);
  // 1.
  if (0 == kept)
    return 0;
  const bool all = kept == n;
  if (!all)
    list_live(x);
  r.n = kept;
  r.cols.clear();
  for (size_t k = 0; k < x.plan.out_cols.size(); ++k) {
    const int32_t c = x.plan.out_cols[k];
    const column_t &col = x.cols[c];
    const fx_type_t type = x.out_types[k];
    uint8_t *values = x.out_values[k].data();
    uint8_t *flags = x.out_flags[k].data();
    if (all) {
      // 2. With every row live, live has a zero byte a row: no null.
      r.cols.push_back(
          {type, col.values, col.flags ? col.flags : x.live.data()});
      continue;
    }
    // 3.
    pick_type(type, col.values, x.sel.data(), kept, values);
    if (col.flags)
      pick<1>(col.flags, x.sel.data(), kept, flags);
    else
      memset(flags, 0, kept);
    r.cols.push_back({type, values, flags});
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
  if (0 != finish_aggregates(x))
    return -1;
  fill_result(x, 1, r);
  return 0;
}

/* Open a child on the next spill file that has rows: the same plan, over
 * the rows of the file, a level deeper. Returns 0, 1 if no file is left, or
 * -1 with the error set. */
int open_next_child(fx_exec_t &x) {
  while (x.next_bucket < FX_SPILL_FILES) {
    const uint32_t b = x.next_bucket++;
    if (!x.sp_started || !x.sp_writer.has(b))
      continue;
    // The child's plan reads the spilled columns, in their order.
    fx_plan_t cp;
    // The spill holds the calcs' values too, as columns of the source's.
    cp.columns = x.sp_layout.type;
    for (int32_t c : x.plan.group_cols)
      cp.group_cols.push_back(x.sp_pos[c]);
    for (const fx_agg_t &a : x.plan.aggs)
      cp.aggs.push_back(
          {a.kind, FX_AGG_COUNT_STAR == a.kind ? -1 : x.sp_pos[a.col]});
    cp.memory_limit = x.plan.memory_limit;
    cp.spill = x.plan.spill;
    cp.cancel = x.plan.cancel;
    // The child's source owns the file, and deletes it.
    fx_source_t src;
    if (0 !=
        fx_spill_open_source(x.sp_reg, x.sp_layout, x.sp_writer.take(b), src))
      return -1;
    if (0 != open_level(cp, src, x.level + 1, x.child))
      return -1;
    // The child shares the files' registry, for the spill it may make.
    x.child->sp_reg = x.sp_reg;
    return 0;
  }
  return 1;
}

/* Run the pipeline to the end, once, and then give the groups, a batch at a
 * time: the table's, then each spill file's. */
int next_groups(fx_exec_t &x, fx_result_t &r) {
  while (!x.done) {
    const int rc = pull_batch(x);
    if (rc < 0)
      return -1;
    if (rc > 0)
      break;
    if (0 != prepare_batch(x) || 0 != aggregate_groups(x))
      return -1;
  }
  if (!x.done) {
    x.source_done = true;
    x.done = true;
    // A child's source is a spill file, now read: its close deletes the file,
    // so that the rows are not on disk twice while the child's children run.
    if (x.level > 0) {
      x.src.close(x.src.ctx);
      x.src.close = nullptr;
    }
    if (x.sp_started) {
      // A level that holds no group would send every row down a level, and
      // the next would hold none either.
      if (0 == x.groups.count())
        return fx_set_error(FX_ERR_LIMIT, "the memory limit holds no group");
      if (0 != x.sp_writer.finish())
        return -1;
    }
  }
  for (;;) {
    const int n = emit_groups(x);
    if (n < 0)
      return -1;
    if (n > 0) {
      fill_result(x, n, r);
      return 0;
    }
    if (!x.table_freed) {
      // The table is done: free it, so that a child has the memory.
      x.groups.release();
      x.table_freed = true;
    }
    if (x.child) {
      const int rc = fx_next(x.child, r);
      if (rc <= 0)
        return rc;
      fx_close(x.child);
      x.child = nullptr;
    }
    const int rc = open_next_child(x);
    if (rc != 0)
      return rc;
  }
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
    if (0 != gather_rows(x, r))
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
  if (0 != fx_column_types(plan, x.types))
    return -1;
  x.cols.resize(x.types.size());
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
  // A calc that is read needs the columns it reads: a calc comes after
  // those, so one pass from the last to the first marks them all.
  const size_t nsrc = plan.columns.size();
  for (size_t k = plan.calcs.size(); k-- > 0;) {
    if (!x.cols[nsrc + k].used)
      continue;
    for (int32_t c : plan.calcs[k].cols)
      x.cols[c].used = true;
  }
  for (column_t &col : x.cols) {
    if (col.used)
      col.merged.resize(FX_BATCH_MAX);
  }
  // The room is made first, so that a program made has a place.
  x.calc_prog.reserve(plan.calcs.size());
  x.calc_run.reserve(plan.calcs.size());
  for (size_t k = 0; k < plan.calcs.size(); ++k) {
    ty_prog_t *prog = nullptr;
    ty_run_t *run = nullptr;
    if (0 != ty_prog_compile(plan.calcs[k].program.data(),
                             plan.calcs[k].program.size(), &prog))
      return fx_set_error(FX_ERR_INVALID, ty_errmsg());
    x.calc_prog.push_back(prog);
    if (0 != ty_run_new(prog, FX_BATCH_MAX, &run))
      return fx_error_from_ty();
    x.calc_run.push_back(run);
  }
  x.live.resize(FX_BATCH_MAX);
  if (plan.aggs.empty() || !plan.group_cols.empty())
    x.sel.resize(FX_BATCH_MAX);
  if (0 != fx_result_types(plan, x.out_types))
    return -1;
  for (const fx_agg_t &agg : plan.aggs) {
    agg_state_t s;
    s.agg = agg;
    s.in_type = FX_AGG_COUNT_STAR == agg.kind ? TY_EVAL_I64 : x.types[agg.col];
    s.out_type = x.out_types[plan.group_cols.size() + x.aggs.size()];
    x.aggs.push_back(s);
  }
  x.grouped = !plan.group_cols.empty();
  if (x.grouped) {
    std::vector<fx_type_t> key_types;
    for (int32_t c : plan.group_cols)
      key_types.push_back(x.types[c]);
    x.groups.init(key_types, x.aggs.size(), plan.memory_limit);
    // Each level hashes with a seed of its own.
    x.groups.set_seed(fx_spill_seed(x.level));
    x.addr.resize(FX_BATCH_MAX);
    x.miss.resize(FX_BATCH_MAX);
    x.key_cols.resize(key_types.size());
    if (!plan.spill.dir.empty()) {
      // A spilled row has the keys and the aggregates' columns, each once.
      x.sp_pos.assign(x.types.size(), -1);
      std::vector<fx_type_t> types;
      auto add = [&](int32_t c) {
        if (x.sp_pos[c] < 0) {
          x.sp_pos[c] = static_cast<int32_t>(x.sp_cols.size());
          x.sp_cols.push_back(c);
          types.push_back(x.types[c]);
        }
      };
      for (int32_t c : plan.group_cols)
        add(c);
      for (const fx_agg_t &agg : plan.aggs) {
        if (FX_AGG_COUNT_STAR != agg.kind)
          add(agg.col);
      }
      x.sp_layout.init(types);
      x.sp_values.resize(types.size());
      x.sp_flags.resize(types.size());
    }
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
  return open_level(plan, src, 0, out);
}

static int open_level(const fx_plan_t &plan, const fx_source_t &src, int level,
                      fx_exec_t *&out) {
  fx_exec_t *x = nullptr;
  try {
    // The execution owns the source from here: its destructor closes it.
    x = new fx_exec_t{};
    x->src = src;
    x->level = level;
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
  } catch (const std::bad_alloc &) {
    // The source is fx's even when there was no room to make the execution.
    if (x)
      delete x;
    else if (src.close)
      src.close(src.ctx);
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  } catch (...) {
    // The source is fx's even when there was no room to make the execution.
    if (x)
      delete x;
    else if (src.close)
      src.close(src.ctx);
    return fx_set_error(FX_ERR_INTERNAL, "an exception inside fx");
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
    if (0 == rc)
      exec->stats.rows_out += r.n;
    return rc;
  } catch (const std::bad_alloc &) {
    exec->failed = true;
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  } catch (...) {
    exec->failed = true;
    return fx_set_error(FX_ERR_INTERNAL, "an exception inside fx");
  }
}

/* Free an execution and close its source. */
void fx_close(fx_exec_t *exec) { delete exec; }

/* What an execution has done so far. */
void fx_exec_stats(const fx_exec_t *exec, fx_stats_t &out) {
  out = {};
  if (nullptr == exec)
    return;
  out = exec->stats;
  fx_spill_stats(exec->sp_reg.get(), out);
}

/* Show a batch of results as a batch of a source. */
int fx_batch_of_result(const fx_result_t &r, uint32_t max_n,
                       fx_batch_t &batch) {
  if (r.n > max_n || r.cols.size() != batch.cols.size())
    return fx_set_error(FX_ERR_INVALID,
                        "a plan does not fit the results it reads");
  batch.n = r.n;
  for (size_t c = 0; c < r.cols.size(); ++c)
    batch.cols[c] =
        ty_chunk_vec_t{r.n, r.cols[c].values, nullptr, 0, r.cols[c].flags};
  return 0;
}

/* The next of the source of an execution: its next batch of results. */
static int exec_source_next(void *ctx, uint32_t max_n, fx_batch_t &batch) {
  auto *x = static_cast<fx_exec_t *>(ctx);
  const int rc = fx_next(x, x->given.result);
  return 0 != rc ? rc : fx_batch_of_result(x->given.result, max_n, batch);
}

/* The close of the source of an execution: keep its counts, and close it. */
static void exec_source_close(void *ctx) {
  auto *x = static_cast<fx_exec_t *>(ctx);
  if (nullptr != x->given.stats)
    fx_exec_stats(x, *x->given.stats);
  fx_close(x);
}

/* A source of an execution's results. */
fx_source_t fx_exec_source(fx_exec_t *exec, fx_stats_t *stats) {
  exec->given.stats = stats;
  return {exec_source_next, exec_source_close, exec};
}
