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

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <random>
#include <span>
#include <string>
#include <unordered_set>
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
 * 0, or -1 with SM_ERR_INTERRUPTED if the calling thread is to stop its
 * work (sm_should_stop()): a relaxed load with nothing pending. The loops
 * of an analyze ask it at each row. An analyze writes nothing before its
 * end, so one that stops leaves nothing to undo.
 */
int analyze_check_stop();

/* The most items analyze_sort sorts at once, milliseconds of work. */
constexpr size_t sort_piece = 1 << 16;

/*
 * Sort v by less, as std::sort, but stop for an interrupt: std::sort
 * cannot, and takes seconds over a sample of millions. Returns 0, or -1
 * with SM_ERR_INTERRUPTED and v's items lost. A sample of the default
 * target is one piece; a larger one needs memory for half its items.
 * 1. Sort each piece of sort_piece items.
 * 2. Merge the sorted runs two by two, until one is left. The shorter run
 *    of a pair moves out to a buffer, and the two merge into its place:
 *    from the front if it is the left one, from the back if the right.
 */
template <typename T, typename F> int analyze_sort(std::vector<T> &v, F less) {
  const size_t n = v.size();
  // 1. The pieces.
  for (size_t lo = 0; lo < n; lo += sort_piece) {
    if (analyze_check_stop() != 0) {
      return -1;
    }
    std::sort(v.begin() + lo, v.begin() + std::min(n, lo + sort_piece), less);
  }
  // 2. The merges.
  std::vector<T> buf;
  if (n > sort_piece) {
    // The shorter run's most, at once: a buffer that grew would hold the
    // items of the old one and the new.
    buf.reserve(n / 2);
  }
  for (size_t width = sort_piece; width < n; width *= 2) {
    for (size_t lo = 0; lo + width < n; lo += 2 * width) {
      const size_t mid = lo + width, hi = std::min(n, lo + 2 * width);
      if (hi - mid < width) {
        buf.assign(std::make_move_iterator(v.begin() + mid),
                   std::make_move_iterator(v.begin() + hi));
        size_t i = mid, j = buf.size(), k = hi;
        while (j > 0) {
          if (analyze_check_stop() != 0) {
            return -1;
          }
          v[--k] = std::move(i > lo && less(buf[j - 1], v[i - 1]) ? v[--i]
                                                                  : buf[--j]);
        }
        continue;
      }
      buf.assign(std::make_move_iterator(v.begin() + lo),
                 std::make_move_iterator(v.begin() + mid));
      size_t i = 0, j = mid, k = lo;
      while (i < buf.size()) {
        if (analyze_check_stop() != 0) {
          return -1;
        }
        v[k++] = std::move(j < hi && less(v[j], buf[i]) ? v[j++] : buf[i++]);
      }
    }
  }
  return 0;
}

/*
 * One sampled row: its _id and its tuple, as sm2 encodes it; in a
 * table with a primary key, its key too, the sample's order. A column
 * store table's has its place among the rows its row groups store for
 * its _id, the sample's order, and its values as its stats key stores
 * them for its tuple (rg_row_next).
 */
struct sample_row_t {
  uint64_t id;
  std::string tuple;
  std::string key;
};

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
   * A column store table's distinct non-null values of each column, by
   * position, as the sketches of its row groups count them
   * (../COLSTATS_PLAN.md §3.4): 0 where they cannot. Empty for a row
   * store table.
   */
  std::vector<double> sketch;
  /*
   * A column store table's live rows in its row groups: the rows its
   * sample and its sketches are of. The delta store's are not.
   */
  double rg_rows = 0;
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
 * rows between the keys at its two ends (tbl_keys_at), one drawn
 * from each of equal parts of the table, after a pilot of a few, by
 * Floyd's algorithm, that measures the rows a slot. It reads five
 * times the rows it keeps, within the budget. Its rows are estimated as the
 * rows read per byte the slots read span, by sm1's estimate, times the bytes of
 * all of them: a slot spans whole data blocks, as the estimate resolves its
 * ends, not a page's share exactly.
 *
 * A column store table's sample is of the rows its row groups store for
 * it instead (../COLSTATS_PLAN.md §3): live_rows is exact, runs is the
 * row groups with a live row, and ids_covered is 0.
 */
int sample_table(table_t *table, int32_t target, std::mt19937_64 &rng,
                 sample_t &out);

/*
 * k distinct numbers drawn uniformly from 0..n-1, sorted: Floyd's
 * algorithm, which draws k numbers and looks at no others. For a small
 * k: it does not look for an interrupt.
 */
std::vector<uint64_t> floyd(uint64_t n, uint64_t k, std::mt19937_64 &rng);

/*
 * floyd() into out, for the many slots of a sample, but stopping for an
 * interrupt. Returns 0, or -1 with SM_ERR_INTERRUPTED.
 */
int floyd_or_stop(uint64_t n, uint64_t k, std::mt19937_64 &rng,
                  std::vector<uint64_t> &out);

/*
 * k more slots of 0..slots-1, none in chosen, spread evenly: one drawn
 * uniformly from each of k equal parts of the slots left, into out,
 * sorted. At least k are left. Slots drawn far and wide at random leave
 * gaps in the histogram of a column that follows the rows' order. Returns
 * 0, or -1 if an interrupt stops it.
 */
int more_slots(uint64_t slots, const std::unordered_set<uint64_t> &chosen,
               uint64_t k, std::mt19937_64 &rng, std::vector<uint64_t> &out);

/*
 * The statistics of one column or expression, from its values over a
 * sample, in the sample's order -- _id order, or key order in a
 * table with a primary key -- with their null
 * flags (../STATISTICS.md §9.5): PostgreSQL's compute_scalar_stats,
 * comparing values by their key under col. totalrows is the table's
 * estimated live rows. valid is false if the sample had no rows, and
 * out then says nothing; out's index and position are the caller's
 * to set. sketch, if over 0, is a sketch's count of the distinct
 * non-null values of every row, TY_CHUNK_SKETCH_WIDTH wide, wide values
 * and those out of line too (../COLSTATS_PLAN.md §3.6).
 */
int compute_scalar_stats(const sm2::key_column_t &col,
                         std::span<const sm2::datum_t> values,
                         std::span<const bool> isnull, int32_t target,
                         double totalrows, bool &valid, stat_t &out,
                         double sketch = 0);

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
