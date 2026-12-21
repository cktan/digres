/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * analyze.h -- what tbl_analyze is built from (../STATISTICS.md §9.4,
 * ../STATISTICS.md §9.5): the sample of a table's rows, and the estimators run
 * over it. Internal to sm3.
 */
#ifndef SM3_ANALYZE_H
#define SM3_ANALYZE_H

#include "sm3.h"

#include <cstdint>
#include <random>
#include <span>
#include <string>
#include <vector>

namespace sm3 {

/* The rows a sample is after: 300 a unit of statistics target. */
constexpr uint64_t rows_per_target = 300;

/*
 * The most _ids a sample covers, as a multiple of the rows it is
 * after: what bounds its reads, whatever the table's size.
 */
constexpr uint64_t budget_factor = 10;

/*
 * One sampled row: its _id and its tuple, as sm2 encodes it; in a
 * table with a primary key, its key too, the sample's order.
 */
struct sample_row_t {
  uint64_t id;
  std::string tuple;
  std::string key;
};

/*
 * The bits of a hash that pick a register of a column store table's
 * sketch: 4,096 registers, 4 KB a column, an error of about 2%
 * (../COLANALYZE_PLAN.md §9).
 */
constexpr int sketch_width = 12;

/* A table's sample, and what reading it found. */
struct sample_t {
  std::vector<sample_row_t> rows; /* kept, uniform, in key order */
  uint64_t rowno_limit = 0;       /* N, the last _id handed out */
  int32_t run_length = 0;         /* B, _ids a run; rows a slot, keyed */
  uint64_t runs = 0;              /* runs read; slots, keyed */
  uint64_t ids_covered = 0;       /* _ids the runs spanned */
  uint64_t bytes_covered = 0;     /* bytes the slots spanned, keyed */
  uint64_t rows_read = 0;         /* live rows found in them */
  double live_rows = 0;           /* the estimate of the table's */
  int32_t avg_row_bytes = 0;      /* over the rows read */
  bool whole = false;             /* every _id 1..N was covered */
  /*
   * A column store table's distinct values of each column, by position,
   * as its RG keys say: 0 where they cannot (../COLSTORE.md §12.1).
   */
  std::vector<double> rg_distinct;
  /*
   * A column store table's distinct non-null values of each column, by
   * position, as a sketch of every value read counts them
   * (../COLANALYZE_PLAN.md §3.2): empty if the sample keeps every row.
   * sketch_whole: every row group was read, so the sketch saw every
   * value.
   */
  std::vector<double> sketch;
  bool sketch_whole = false;
};

/*
 * Sample the table, open in a transaction, for target: up to
 * rows_per_target x target rows, read through forward cursors at
 * the transaction's snapshot, in runs of B _ids whose slots are
 * chosen by Floyd's algorithm, never by walking the table. It
 * reads at most budget_factor x the rows it is after, in _ids;
 * a sparse table may then give fewer rows. rng makes the draws.
 *
 * A table with a primary key has its slots in key order instead
 * (../ROWSTORE.md §2.6): each a page's share of its bytes, the
 * rows between the keys at its two ends (tbl_keys_at), chosen by
 * Floyd's algorithm as runs are, after a pilot of a few that
 * measures the rows a slot. Its rows are estimated as the rows
 * read per byte the slots read span, by sm1's estimate, times the
 * bytes of all of them: a slot spans whole data blocks, as the
 * estimate resolves its ends, not a page's share exactly.
 *
 * A column store table's sample is of its row groups and its delta
 * store instead (../COLSTORE.md §12.1): live_rows is exact, runs is
 * the row groups read, and ids_covered is 0.
 */
int sample_table(table_t *table, int32_t target, std::mt19937_64 &rng,
                 sample_t &out);

/*
 * k distinct numbers drawn uniformly from 0..n-1, sorted: Floyd's
 * algorithm, which draws k numbers and looks at no others.
 */
std::vector<uint64_t> floyd(uint64_t n, uint64_t k, std::mt19937_64 &rng);

/*
 * The statistics of one column or expression, from its values over a
 * sample, in the sample's order -- _id order, or key order in a
 * table with a primary key -- with their null
 * flags (../STATISTICS.md §9.5): PostgreSQL's compute_scalar_stats,
 * comparing values by their key under col. totalrows is the table's
 * estimated live rows. valid is false if the sample had no rows, and
 * out then says nothing; out's index and position are the caller's
 * to set. distinct_floor, if over 0, is a count of the column's
 * distinct non-null values that the sample need not have seen: the
 * result is at least it, less than the rows. sketch, if over 0, is a
 * sketch's count of the column's distinct non-null values over the rows
 * read, and sketch_whole says the rows read were every row
 * (../COLANALYZE_PLAN.md §3.3).
 */
int compute_scalar_stats(const sm2::key_column_t &col,
                         std::span<const sm2::datum_t> values,
                         std::span<const bool> isnull, int32_t target,
                         double totalrows, bool &valid, stat_t &out,
                         double distinct_floor = 0, double sketch = 0,
                         bool sketch_whole = false);

/*
 * tbl_analyze, with the sample's draws made by rng, in the table's
 * transaction. With wait false it is tbl_tryanalyze: 1, having
 * sampled nothing, if another analyze of the table holds its
 * statistics' lock.
 * 1. Take the table's statistics' lock.
 * 2. Sample the table.
 * 3. Estimate every live column's statistics.
 * 4. Record them with its sizes and its indexes'.
 */
int analyze_table(table_t *table, int32_t target, std::mt19937_64 &rng,
                  bool wait = true);

} // namespace sm3

#endif /* SM3_ANALYZE_H */
