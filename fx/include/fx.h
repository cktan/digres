/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx.h -- the columnar executor: it runs a scan, a filter, an
 * aggregation and a hash join on batches of ty's vectors (FX_DESIGN.md,
 * JOIN_PLAN.md). digres calls it for a subtree of a plan; a worker can call
 * it on a fragment.
 *
 * fx knows no SQL, no PostgreSQL, no table and no sm: a caller gives it
 *   - a plan, the typed description of a pipeline, and
 *   - a source, which hands out batches of rows as ty vectors.
 * fx gives back batches of results, also ty vectors. The plan's filter is
 * a ty program (ty_eval.h), as its text.
 *
 * Conventions, as in ty.h and sm.h:
 *
 *   - A function returning int returns 0 on success and -1 on failure;
 *     fx_errnum() and fx_errmsg() then say why. The error state is per
 *     thread. No C++ exception leaves fx. fx_next also returns 1 at the
 *     end of the rows.
 *   - A call that yields a handle hands it back through its last
 *     parameter, set only on success.
 *   - A handle belongs to one thread at a time.
 *
 * How a caller runs a plan:
 *
 *   fx_plan_t plan;                  // fill it in
 *   fx_source_t src{next, close, ctx};
 *   fx_exec_t *exec;
 *   if (0 != fx_open(plan, src, exec)) ...   // src is fx's from here on
 *   fx_result_t r;
 *   while (0 == (rc = fx_next(exec, r))) ...  // use r before the next call
 *   fx_close(exec);                  // also closes src
 */
#ifndef FX_H
#define FX_H

#include <stdint.h>

#include <string>
#include <vector>

#include "ty_chunk.h"
#include "ty_eval.h"
#include "ty_vec.h"

/* The most rows a batch has: what a source is asked for and fx handles. */
constexpr uint32_t FX_BATCH_MAX = TY_CHUNK_READ_MAX;

/* ---- errors ---- */

typedef enum fx_errnum_t {
  FX_OK = 0,

  FX_ERR_INVALID = 1,     /* a plan or an argument that is not valid */
  FX_ERR_NOMEM = 2,       /* an allocation failed */
  FX_ERR_UNSUPPORTED = 3, /* valid, but fx does not run it yet */
  FX_ERR_SOURCE = 4,      /* the source failed: its message is kept */
  FX_ERR_EVAL = 5,        /* a ty error while running: fx_errty() */
  FX_ERR_LIMIT = 6,       /* the groups outgrew plan.memory_limit */
  FX_ERR_SPILL = 7,       /* a spill file failed: its message is kept */
  FX_ERR_INTERNAL = 8,    /* a fault of fx: a bug */
  FX_ERR_INTERRUPTED = 9, /* the host's check stopped the plan */

  /* The highest code; move it when one is appended. */
  FX_ERR_LAST = FX_ERR_INTERRUPTED
} fx_errnum_t;

/* The calling thread's last error code, FX_OK if none. */
fx_errnum_t fx_errnum(void);

/* The calling thread's last error message; "no error" if none. */
const char *fx_errmsg(void);

/*
 * The ty error of an FX_ERR_EVAL, such as TY_ERR_RANGE or TY_ERR_DIVZERO,
 * and fx_eval_row() the row of the batch that failed; TY_OK and 0 for any
 * other error. A caller maps the code to its own error, such as a SQLSTATE.
 */
ty_errnum_t fx_errty(void);
uint32_t fx_eval_row(void);

/* The name of code, such as "FX_ERR_INVALID". */
const char *fx_errname(fx_errnum_t code);

/*
 * Record code and msg as the calling thread's error, and return -1. A
 * source calls it before it returns -1, with FX_ERR_SOURCE and its own
 * message: fx then keeps it as it is.
 */
int fx_set_error(fx_errnum_t code, const char *msg);

/* ---- the source ---- */

/*
 * The types of a column: ty_eval.h's, as the C types of their vectors. A d64
 * or a d128 is a decimal's integer value, int64_t or ty_int128_t (16-byte
 * aligned, or fx copies the column); its scale is the caller's, so a sum of
 * a column has the column's scale. A decimal is no key.
 *
 * A bool is one byte, 0 for false or 1 for true, in a source's batch and in a
 * result. Any other byte is not valid, and fx does not look for it: two keys
 * are equal if their bytes are, so a 2 would be a group of its own. The byte
 * of a null or a dead row may be anything.
 */
typedef ty_eval_type_t fx_type_t;

/*
 * A batch of n rows, at most the max_n asked for. cols has one entry for
 * each column of the plan, in the plan's order; fx reads the columns the
 * plan uses and no others, so an entry the plan does not use may be
 * zero. A column is a ty_chunk_vec_t (ty_chunk.h): flat, or a dictionary
 * of codes. Its flags are 0 or TY_VEC_NULL, or nullptr for no null.
 *
 * dead is nullptr, or n bytes, a row's byte TY_VEC_NOTVALID if the row is
 * not visible, else 0: sm's deleted rows. A dead row's values mean nothing:
 * its dictionary code may be out of range, where a live row's, null or not,
 * is an error. The arrays have an entry for it all the same.
 *
 * Everything a batch points to stays valid until the next call of the
 * source's next, or its close.
 */
typedef struct fx_batch_t {
  uint32_t n = 0;
  std::vector<ty_chunk_vec_t> cols;
  const uint8_t *dead = nullptr;
} fx_batch_t;

/*
 * Where rows come from. next fills batch with the next batch, with n at
 * least 1, and returns 0; or returns 1 past the last; or fails with
 * fx_set_error(FX_ERR_SOURCE, ...) and returns -1. batch.cols has the
 * plan's columns already. close frees the source's state; it may be
 * nullptr, and fx calls it once.
 */
typedef struct fx_source_t {
  int (*next)(void *ctx, uint32_t max_n, fx_batch_t &batch);
  void (*close)(void *ctx);
  void *ctx;
} fx_source_t;

/* ---- a cancel ---- */

/*
 * How the host stops a plan that runs, for a cancel or a timeout.
 *
 * check  optional: returns 0 to go on. A nonzero return fails the call with
 *        FX_ERR_INTERRUPTED, and then only the close is allowed. The host
 *        keeps its own message.
 * ctx    the argument of check. What it points to must stay valid until
 *        fx_close, or fx_join_close.
 *
 * fx calls check on the thread that calls fx_next or fx_join_next:
 *   - before each batch it reads, from a source or from a spill file;
 *   - for each block of rows, at most 256 KB, as a join makes its table, and
 *     as it looks there for the rows with no match;
 *   - after each partition a join moves to a file.
 * It does not as the table of an aggregate's groups grows, which is one pass
 * over the groups in memory.
 */
typedef struct fx_cancel_t {
  int (*check)(void *ctx) = nullptr;
  void *ctx = nullptr;
} fx_cancel_t;

/* ---- the spill ---- */

/*
 * Where a grouped aggregation writes the rows of the groups that do not fit
 * in memory (SPILL_PLAN.md). The files are sm0's row files (sm/RFILE.md),
 * made by fx in dir, and deleted by fx when the execution ends, as an error
 * unwinds too. With dir empty the plan has no spill, and groups past the
 * memory limit fail with FX_ERR_LIMIT.
 *
 * dir     the directory of the files, which fx makes if it is not there.
 * prefix  a name the files start with, "fx_spill" if empty.
 * grow    optional: called before a file grows by bytes. A nonzero return
 *         refuses, and fx fails with FX_ERR_SPILL, as for a limit on
 *         temporary files. The caller keeps its own message.
 * gone    optional: called when a file that was made is deleted, with its
 *         path and size, for a log. It must not fail.
 * ctx     the argument of the two.
 *
 * fx calls them on the thread that calls fx_next and fx_close. An execution
 * has copies of dir and prefix; what ctx points to must stay valid until
 * fx_close, or fx_join_close.
 */
typedef struct fx_spill_t {
  std::string dir;
  std::string prefix;
  int (*grow)(void *ctx, uint64_t bytes) = nullptr;
  void (*gone)(void *ctx, const char *path, uint64_t bytes) = nullptr;
  void *ctx = nullptr;
} fx_spill_t;

/* ---- the plan ---- */

typedef enum fx_agg_kind_t {
  FX_AGG_COUNT_STAR, /* count(*): int64 */
  FX_AGG_COUNT,      /* count(col): int64 */
  FX_AGG_SUM, /* sum(col): of i16 and i32, an i64; of d64 and d128, a d128 */
  FX_AGG_MIN, /* min(col): the column's type; NaN above every number */
  FX_AGG_MAX  /* max(col) */
} fx_agg_kind_t;

typedef struct fx_agg_t {
  fx_agg_kind_t kind;
  int32_t col = -1; /* a column of the plan; not read by count(*) */
} fx_agg_t;

/*
 * A computed column: a ty program of columns, whose result is a vector. Its
 * parameters are vectors of the types of cols, each a source column or an
 * earlier calc; cols is empty for a constant. A calc is column
 * columns.size() + its place in calcs, and a key, aggregate or out column
 * may name it. The filter may not: it runs first. A calc is computed for
 * the rows that pass the filter alone, so a row that fails the filter, or
 * is dead, gives no error.
 */
typedef struct fx_calc_t {
  std::string program;
  std::vector<int32_t> cols;
} fx_calc_t;

/*
 * A pipeline: scan the source, keep the rows the filter passes, then
 * either aggregate them or give the columns asked for.
 *
 * columns   the source's columns, their types, in order.
 * calcs     the computed columns, after the source's, in order. The filter
 *           reads the source's columns alone.
 * filter    a ty program of the source's columns, or empty for none. Its
 *           parameters are vectors of the types of filter_cols, and its
 *           result is a bool vector: a row passes if the result is true;
 *           false or null drops it. A constant is in the text, so a
 *           caller builds the text with the statement's values.
 * filter_cols  the column each parameter of the program reads.
 * group_cols  the key columns, of i16, i32, i64 or bool: with them the
 *           aggregates are of each group, and fx gives a row for each
 *           distinct key, the keys then the aggregates, in no order a
 *           caller may rely on. A null key is a group of its own. With no
 *           row in, no row out. With group_cols and no aggs, each key once.
 * aggs      the aggregates, over every row that passes. With no
 *           group_cols, one row of results, an aggregate a column,
 *           whatever the rows' number.
 * out_cols  with no aggs and no group_cols, fx gives the rows themselves:
 *           the columns to give, in this order.
 * memory_limit  the bytes the groups may take: their rows and the hash
 *           table. A plan whose groups need more spills the rows of the
 *           groups that do not fit, if it has a spill; with none it fails
 *           with FX_ERR_LIMIT, before the memory is taken. It does not
 *           count the buffers of the spill's files, 1 MB a side, nor the
 *           10,000 rows of buffers for each result column and level. A
 *           plan with keys needs more than 0.
 * spill     where the spill's files go, or dir empty for none.
 * cancel    how the host stops the plan, with a spill or with none.
 */
typedef struct fx_plan_t {
  std::vector<fx_type_t> columns;
  std::vector<fx_calc_t> calcs;
  std::string filter;
  std::vector<int32_t> filter_cols;
  std::vector<int32_t> group_cols;
  std::vector<fx_agg_t> aggs;
  std::vector<int32_t> out_cols;
  uint64_t memory_limit = 256ull << 20;
  fx_spill_t spill = {};
  fx_cancel_t cancel = {};
} fx_plan_t;

/*
 * Compile the text of a plan into out (FX_DESIGN.md section 7):
 *
 *   (plan [x:i32 z:f64]                   the source's columns
 *     (filter (cmp.lt.i32.vs x 20000))
 *     (agg (count) (sum x) (min z)))      or: (out z x)
 *
 * The filter is a ty expression of the columns' names; fx gives ty the
 * parameters of the columns it reads, and compiles it here. Returns 0, or -1
 * with FX_ERR_INVALID and "line:col: why", a place in text, for an
 * expression's error too; out is then unchanged. A plan the text makes is the
 * one fx_plan_t of the same fields would be.
 */
int fx_plan_compile(const char *text, size_t len, fx_plan_t &out);

/* ---- running ---- */

typedef struct fx_exec_t fx_exec_t;

/* One column of a result: n values and n flags, 0 or TY_VEC_NULL. */
typedef struct fx_out_col_t {
  fx_type_t type;
  const void *values;
  const uint8_t *flags;
} fx_out_col_t;

/* A batch of results, valid until the next fx_next or fx_close. Its arrays
 * may be the source's own, when every row of a batch passes. */
typedef struct fx_result_t {
  uint32_t n = 0;
  std::vector<fx_out_col_t> cols;
} fx_result_t;

/*
 * Check plan and make an execution of it over src. Whatever the outcome,
 * src is fx's after the call: on failure it is closed here. A plan fails
 * as FX_ERR_INVALID if a column, a program or a type does not fit, and
 * FX_ERR_UNSUPPORTED if it asks for what fx does not run yet, such as the
 * sum of an int8.
 */
int fx_open(const fx_plan_t &plan, const fx_source_t &src, fx_exec_t *&out);

/*
 * The next batch of results into r: 0 with at least one row; 1 when there
 * are no more; -1 on failure, and then only fx_close is allowed. With
 * aggregates and no keys there is one batch of one row, and then 1; with
 * keys, batches of at most FX_BATCH_MAX groups.
 */
int fx_next(fx_exec_t *exec, fx_result_t &r);

/* Free an execution and close its source; nullptr is nothing. */
void fx_close(fx_exec_t *exec);

/*
 * What an execution, or a join, has done so far, for a host to show. It is
 * complete once the last call of next gave 1.
 *
 * rows_in       the rows the source gave, but for the dead; of a join, those
 *               of the probe side.
 * build_rows    the same, of a join's build side; else 0.
 * rows_removed  the rows of rows_in that the filter dropped.
 * rows_out      the rows given: of a plan with keys, its groups.
 * spill_rows    the rows written to spill files, at every level: a row
 *               that goes down two levels counts twice. Of a join, the rows
 *               of both sides.
 * spill_bytes   the bytes of those rows.
 * spill_depth   the levels of spill: 0 for none, 2 if the rows of a file
 *               spilled again.
 */
typedef struct fx_stats_t {
  uint64_t rows_in = 0;
  uint64_t build_rows = 0;
  uint64_t rows_removed = 0;
  uint64_t rows_out = 0;
  uint64_t spill_rows = 0;
  uint64_t spill_bytes = 0;
  uint32_t spill_depth = 0;
} fx_stats_t;

/* What exec has done so far into out: nothing, for nullptr. */
void fx_exec_stats(const fx_exec_t *exec, fx_stats_t &out);

/*
 * A source of exec's results, for a plan or a join over them: pass it to
 * fx_open or to fx_join_open. It cannot fail.
 *
 * The source owns exec from this call: its close closes exec, and with it
 * exec's own source, so a chain of them closes from the last. The caller
 * calls neither fx_next nor fx_close on exec again. A source that fx is never
 * given is the caller's to close.
 *
 * The plan that reads it has the columns of fx_result_types(), in order; fx
 * checks their number alone. A failure of exec is a failure of the plan, with
 * exec's error as it is.
 *
 * stats is nullptr, or where the close writes what exec did, as
 * fx_exec_stats: it must stay valid until then.
 */
fx_source_t fx_exec_source(fx_exec_t *exec, fx_stats_t *stats);

/* The type of each column a plan's execution gives, in order. */
int fx_result_types(const fx_plan_t &plan, std::vector<fx_type_t> &out);

/* ---- the hash join (JOIN_PLAN.md) ---- */

/*
 * The kind of a join. The probe side is the left, and the build side the
 * right: the build side is the one held in memory, so the smaller.
 *
 * FX_JOIN_INNER  a pair for each probe row and build row that match.
 * FX_JOIN_LEFT   the pairs, and each probe row that has no match, with
 *                nulls for the build columns.
 * FX_JOIN_RIGHT  the pairs, and each build row that has no match, with
 *                nulls for the probe columns.
 * FX_JOIN_FULL   the pairs, and the rows of both sides with no match.
 * FX_JOIN_SEMI   each probe row that has a match, once: IN, EXISTS.
 * FX_JOIN_ANTI   each probe row that has no match: NOT EXISTS. A null key
 *                has no match, so its row is given.
 */
typedef enum fx_join_kind_t {
  FX_JOIN_INNER,
  FX_JOIN_LEFT,
  FX_JOIN_RIGHT,
  FX_JOIN_FULL,
  FX_JOIN_SEMI,
  FX_JOIN_ANTI
} fx_join_kind_t;

/*
 * A join of two sources on equal keys.
 *
 * probe_columns, build_columns  the columns of each source, their types.
 * probe_keys, build_keys  the key columns of each side, as many on each,
 *           and of the same types, pair by pair: i16, i32, i64 or bool. A
 *           null key matches nothing, not even a null.
 * memory_limit  the bytes of the build rows and their table. A build side
 *           that needs more spills whole partitions of its rows, and the
 *           probe rows of the same partitions, if the plan has a spill;
 *           with none the join fails with FX_ERR_LIMIT. The rows of
 *           one key, which no split makes smaller, stay in memory past
 *           the limit; a semi or an anti join keeps one of them.
 * spill, cancel  as for an aggregate.
 *
 * The result has the probe columns and then the build columns; a semi or
 * an anti join has the probe columns only. The rows come in no order a
 * caller may rely on. A filter is the source's: fx filters in a plan of
 * its own, and the join reads the rows that pass.
 */
typedef struct fx_join_plan_t {
  fx_join_kind_t kind = FX_JOIN_INNER;
  std::vector<fx_type_t> probe_columns;
  std::vector<fx_type_t> build_columns;
  std::vector<int32_t> probe_keys;
  std::vector<int32_t> build_keys;
  uint64_t memory_limit = 256ull << 20;
  fx_spill_t spill = {};
  fx_cancel_t cancel = {};
} fx_join_plan_t;

typedef struct fx_join_t fx_join_t;

/*
 * Check plan and make a join of the two sources. Whatever the outcome both
 * sources are fx's after the call: on failure they are closed here. A plan
 * fails as FX_ERR_INVALID if its kind is unknown, a column has an unknown
 * type, or a column or a key does not fit, and as
 * FX_ERR_UNSUPPORTED for a key type that fx does not hash.
 */
int fx_join_open(const fx_join_plan_t &plan, const fx_source_t &build,
                 const fx_source_t &probe, fx_join_t *&out);

/*
 * The next batch of the join's rows into r: 0 with at least one row, 1 when
 * there are no more, -1 on failure and then only fx_join_close is allowed:
 * a later call, or a call with a null join, gives FX_ERR_INVALID. The first
 * call reads the whole build side.
 */
int fx_join_next(fx_join_t *join, fx_result_t &r);

/* Free a join and close its sources; nullptr is nothing. */
void fx_join_close(fx_join_t *join);

/* What join has done so far into out: nothing, for nullptr. */
void fx_join_stats(const fx_join_t *join, fx_stats_t &out);

/* A source of join's rows, which owns join: as fx_exec_source, with the
 * columns of fx_join_result_types(). */
fx_source_t fx_join_source(fx_join_t *join, fx_stats_t *stats);

/* The type of each column a join gives, in order. */
int fx_join_result_types(const fx_join_plan_t &plan,
                         std::vector<fx_type_t> &out);

/* ---- a tree of plans ---- */

typedef enum fx_tree_kind_t {
  FX_TREE_SOURCE, /* a leaf: rows that the host gives */
  FX_TREE_PLAN,   /* a pipeline over kids[0] */
  FX_TREE_JOIN /* a join of kids[0], the probe side, and kids[1], the build */
} fx_tree_kind_t;

/*
 * Plans and joins that read each other, as one value: an aggregate over a
 * join of two filtered tables is a tree of one. A host fills it in, or
 * compiles it from a text, and fx_tree_open runs it.
 *
 * kind     what the node is, and so which of its fields count.
 * columns  of a source: its columns, their types.
 * plan, join  of a plan, and of a join. The columns they read are those the
 *          kids give, in order. fx_tree_open sets their memory_limit, spill
 *          and cancel, for the whole tree.
 * kids     none for a source, one for a plan, two for a join.
 * stats    nullptr, or where the node writes what it did as it closes, as for
 *          fx_exec_source: it must stay valid until then. Not for a source,
 *          nor for the root, whose counts fx_exec_stats gives.
 */
typedef struct fx_tree_t {
  fx_tree_kind_t kind = FX_TREE_SOURCE;
  std::vector<fx_type_t> columns;
  fx_plan_t plan;
  fx_join_plan_t join;
  std::vector<fx_tree_t> kids;
  fx_stats_t *stats = nullptr;
} fx_tree_t;

/*
 * Compile the text of a tree into out (FX_DESIGN.md section 7). It is the
 * text of a plan, where a plan or a join may stand for the columns:
 *
 *   (plan (join inner [[k b_k]]
 *           (plan [k:i32 x:i32] (filter (cmp.lt.i32.vs x 9)) (out k x))
 *           [b_k:i32 y:i32])
 *     (group [x] (count) (sum y)))
 *
 * Each [name:type ...] is a source, and they are numbered in the order of
 * the text. The errors are fx_plan_compile's, and out is then unchanged.
 */
int fx_tree_compile(const char *text, size_t len, fx_tree_t &out);

/* What the plans and the joins of a tree share: the fields of fx_plan_t. */
typedef struct fx_tree_env_t {
  uint64_t memory_limit = 256ull << 20;
  fx_spill_t spill = {};
  fx_cancel_t cancel = {};
} fx_tree_env_t;

/*
 * Check tree and make an execution of it over sources, one for each source of
 * the tree, in their order. The root is a plan: run out with fx_next, and
 * close it with fx_close, which closes the whole tree.
 *
 * env.memory_limit is the tree's: each join, and each plan with keys, gets an
 * equal share of it. The others keep no rows.
 *
 * Whatever the outcome, every source is fx's after the call: on failure they
 * are closed here, each once. A tree fails as its plans and joins do, and as
 * FX_ERR_INVALID if the kids of a node, or their columns, do not fit it, or if
 * there are more or fewer sources than the tree has.
 */
int fx_tree_open(const fx_tree_t &tree, const fx_tree_env_t &env,
                 const std::vector<fx_source_t> &sources, fx_exec_t *&out);

#endif /* FX_H */
