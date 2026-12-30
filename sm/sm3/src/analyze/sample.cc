/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * sample.cc -- the sample an analyze estimates from
 * (../STATISTICS.md §9.4): a pilot of single _ids, then runs of
 * _ids whose slots Floyd's algorithm draws, read through forward
 * cursors, with a reservoir keeping a uniform share of the rows
 * found; in a table with a primary key, slots of its bytes in key
 * order instead (../ROWSTORE.md §2.6). Nothing walks the table:
 * what is read is bounded by the rows wanted, whatever the table's
 * size. A column store table's sample is of the rows and the sketches
 * that each of its row groups stores for it (../COLSTATS_PLAN.md §3).
 */

#include "../colstore/colstore.h"
#include "analyze.h"
#include "sm0_defer.h"
#include "ty.h"
#include "ty_hll.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string_view>
#include <unordered_set>

namespace {

/*
 * The bytes of the rows of a run of _ids. It is short, so that the
 * sample comes from many places: a histogram of a column that follows
 * the _ids has gaps when a few long runs give the sample.
 */
constexpr uint64_t run_bytes = 512;

/* The bytes of a slot of a keyed table: a PostgreSQL page's. */
constexpr uint64_t page_bytes = 8192;

/*
 * The rows a keyed sample reads, as a multiple of the rows it keeps:
 * the slots cannot be made short, as sm1's size estimates place their
 * ends to a data block, so it reads more of them.
 */
constexpr uint64_t keyed_read_factor = 3;

/* The slots of a keyed table's bytes a pilot reads first. */
constexpr uint64_t pilot_slots = 30;

/*
 * A uniform want of the rows offered (Algorithm R), into out.rows,
 * with the count and the bytes of every row offered.
 */
struct reservoir_t {
  sm3::sample_t &out;
  uint64_t want;
  std::mt19937_64 &rng;
  uint64_t bytes = 0;

  /* Offer the row with _id id, key and tuple t. */
  void offer(uint64_t id, std::string_view key, std::string_view t) {
    out.rows_read++;
    bytes += t.size();
    if (out.rows.size() < want) {
      out.rows.push_back({id, std::string(t), std::string(key)});
      return;
    }
    std::uniform_int_distribution<uint64_t> d(0, out.rows_read - 1);
    uint64_t j = d(rng);
    if (j < want) {
      out.rows[j] = {id, std::string(t), std::string(key)};
    }
  }
};

/* A run of _ids, first to last, both included. */
struct run_t {
  uint64_t first;
  uint64_t last;
};

/*
 * Read the rows of runs, sorted and disjoint, through one forward
 * cursor over 1..n, calling emit(id, tuple) for each row found.
 * A row the cursor returns past one run is held for the next, so no
 * seek ever goes back.
 */
template <typename F>
int read_runs(sm3::table_t *table, uint64_t n, const std::vector<run_t> &runs,
              F emit) {
  sm3::scan_t *c = nullptr;
  if (sm3::tbl_scan(table, 1, n, c) != 0) {
    return -1;
  }
  std::unique_ptr<sm3::scan_t, decltype(&sm3::tbl_scanend)> guard(
      c, &sm3::tbl_scanend);
  bool have = false, done = false;
  uint64_t id = 0;
  std::string_view tuple;
  // The next row, into id and tuple: have it, or be done.
  auto next = [&]() {
    if (sm3::analyze_check_stop() != 0) {
      return -1;
    }
    int rc = sm3::tbl_scannxt(c, id, tuple);
    have = rc == 0;
    done = rc == 1;
    return rc < 0 ? -1 : 0;
  };
  for (const run_t &r : runs) {
    if (done) {
      break;
    }
    // Move to the run, unless the row in hand is in it or past it.
    if (!have || id < r.first) {
      if (sm3::tbl_scan_seek(c, r.first) != 0 || next() != 0) {
        return -1;
      }
    }
    while (have && id <= r.last) {
      emit(id, tuple);
      if (next() != 0) {
        return -1;
      }
    }
  }
  return 0;
}

/*
 * k more slots of 0..slots-1, none in chosen, drawn uniformly and
 * sorted. When they are most of what is left, what is left is
 * listed and drawn from; otherwise a draw that hits a slot taken is
 * drawn again, which takes under two draws a slot on average.
 * Returns 0, or -1 if an interrupt stops it.
 */
int more_slots(uint64_t slots, const std::unordered_set<uint64_t> &chosen,
               uint64_t k, std::mt19937_64 &rng, std::vector<uint64_t> &out) {
  out.clear();
  if ((chosen.size() + k) * 2 > slots) {
    // Few slots: the budget bounds them, so listing them is cheap.
    std::vector<uint64_t> left;
    for (uint64_t s = 0; s < slots; s++) {
      if (0 != sm3::analyze_check_stop()) {
        return -1;
      }
      if (!chosen.count(s)) {
        left.push_back(s);
      }
    }
    if (0 != sm3::floyd_or_stop(left.size(), k, rng, out)) {
      return -1;
    }
    for (uint64_t &i : out) {
      i = left[i];
    }
    return 0;
  }
  std::unordered_set<uint64_t> drawn;
  std::uniform_int_distribution<uint64_t> d(0, slots - 1);
  while (drawn.size() < k) {
    if (0 != sm3::analyze_check_stop()) {
      return -1;
    }
    uint64_t s = d(rng);
    if (!chosen.count(s)) {
      drawn.insert(s);
    }
  }
  out.assign(drawn.begin(), drawn.end());
  return sm3::analyze_sort(out, std::less<uint64_t>());
}

/*
 * Read the rows of slots, sorted and distinct, of a table with a
 * primary key whose bytes are cut into s slots, through one cursor
 * in key order, calling emit(key, tuple) for each row found. A
 * slot's rows are those from the key at its start up to the key at
 * its end, the next slot's start, or the table's end for the last
 * (tbl_keys_at). A row the cursor returns past one slot is held for
 * the next, so no seek ever goes back. The bytes the slots span, by
 * sm1's estimate, are added to bytes.
 */
template <typename F>
int read_slots(sm3::table_t *table, uint64_t s,
               const std::vector<uint64_t> &slots, uint64_t &bytes, F emit) {
  // Each slot's two ends as fractions of the bytes, ascending; the
  // last slot's end is the table's.
  std::vector<double> fs;
  for (uint64_t x : slots) {
    fs.push_back(static_cast<double>(x) / s);
    if (x + 1 < s) {
      fs.push_back(static_cast<double>(x + 1) / s);
    }
  }
  std::vector<std::string> keys;
  if (0 != sm3::tbl_keys_at(table, fs, keys)) {
    return -1;
  }
  sm3::scan_t *c = nullptr;
  if (0 != sm3::tbl_scan_rows(table, c)) {
    return -1;
  }
  std::unique_ptr<sm3::scan_t, decltype(&sm3::tbl_scanend)> guard(
      c, &sm3::tbl_scanend);
  bool have = false, done = false;
  uint64_t id = 0;
  std::string_view tuple;
  // The next row, into tuple: have it, or be done.
  auto next = [&]() {
    if (0 != sm3::analyze_check_stop()) {
      return -1;
    }
    int rc = sm3::tbl_scannxt(c, id, tuple);
    have = 0 == rc;
    done = 1 == rc;
    return rc < 0 ? -1 : 0;
  };
  size_t j = 0;
  for (uint64_t x : slots) {
    if (done) {
      break;
    }
    // Looked for at each slot too: one that the row in hand is past reads
    // no row.
    if (0 != sm3::analyze_check_stop()) {
      return -1;
    }
    const std::string &start = keys[j++];
    const std::string *end = x + 1 < s ? &keys[j++] : nullptr;
    uint64_t span;
    if (0 != sm3::tbl_range_size(table, start, end, span)) {
      return -1;
    }
    bytes += span;
    // Move to the slot, unless the row in hand is in it or past it.
    if (!have || sm3::tbl_scan_key(c) < start) {
      if (0 != sm3::tbl_scan_seek_key(c, start) || 0 != next()) {
        return -1;
      }
    }
    while (have && (!end || sm3::tbl_scan_key(c) < *end)) {
      emit(sm3::tbl_scan_key(c), tuple);
      if (0 != next()) {
        return -1;
      }
    }
  }
  return 0;
}

/*
 * Sample a table with a primary key for want rows into out, by
 * slots of its bytes in key order (sample_table, analyze.h).
 */
int sample_by_key(sm3::table_t *table, uint64_t want, std::mt19937_64 &rng,
                  sm3::sample_t &out) {
  // The newest versions' bytes alone: step 4 sets them against
  // tbl_range_size's, which count no older version.
  uint64_t disk, mem;
  if (0 != sm3::tbl_size(table, disk, mem, false)) {
    return -1;
  }
  // 1. The slots, a page of the bytes each, and a pilot of a few,
  // for the rows a slot.
  const uint64_t s =
      std::max<uint64_t>(1, (disk + mem + page_bytes - 1) / page_bytes);
  reservoir_t res{out, want, rng};
  auto keep = [&](std::string_view key, std::string_view t) {
    res.offer(0, key, t);
  };
  std::vector<uint64_t> next = sm3::floyd(s, std::min(s, pilot_slots), rng);
  std::unordered_set<uint64_t> chosen(next.begin(), next.end());
  if (0 != read_slots(table, s, next, out.bytes_covered, keep)) {
    return -1;
  }
  // None found is taken as fewer than one in the pilot.
  auto per_slot = [&]() {
    return out.rows_read > 0 ? static_cast<double>(out.rows_read) /
                                   static_cast<double>(chosen.size())
                             : 1.0 / static_cast<double>(chosen.size() + 1);
  };

  // 2. The budget, in slots: a table it covers is read whole, every
  // row then in the reservoir's draw and counted.
  uint64_t max_slots = std::min<uint64_t>(
      s, std::max<uint64_t>(chosen.size(),
                            static_cast<uint64_t>(std::ceil(
                                sm3::budget_factor * want / per_slot()))));
  const uint64_t target_rows = keyed_read_factor * want;
  if (max_slots == s) {
    out.rows.clear();
    out.rows_read = 0;
    res.bytes = 0;
    sm3::scan_t *c = nullptr;
    if (0 != sm3::tbl_scan_rows(table, c)) {
      return -1;
    }
    std::unique_ptr<sm3::scan_t, decltype(&sm3::tbl_scanend)> guard(
        c, &sm3::tbl_scanend);
    uint64_t id;
    std::string_view t;
    int rc;
    while (0 == (rc = sm3::tbl_scannxt(c, id, t))) {
      keep(sm3::tbl_scan_key(c), t);
      if (0 != sm3::analyze_check_stop()) {
        return -1;
      }
    }
    if (rc < 0) {
      return -1;
    }
    out.whole = true;
    out.live_rows = static_cast<double>(out.rows_read);
    out.runs = s;
  } else {
    // 3. More slots by Floyd until the rows read are target_rows,
    // while the budget lasts, as many as the rows a slot says.
    while (out.rows_read < target_rows && chosen.size() < max_slots) {
      uint64_t more = static_cast<uint64_t>(std::ceil(
          1.2 * static_cast<double>(target_rows - out.rows_read) / per_slot()));
      if (0 !=
          more_slots(s, chosen,
                     std::clamp<uint64_t>(more, 1, max_slots - chosen.size()),
                     rng, next)) {
        return -1;
      }
      chosen.insert(next.begin(), next.end());
      if (0 != read_slots(table, s, next, out.bytes_covered, keep)) {
        return -1;
      }
    }
    // 4. The row count: the rows a byte the slots spanned, times
    // the bytes; with no byte spanned, the rows a slot, times the
    // slots.
    out.live_rows = out.bytes_covered > 0
                        ? static_cast<double>(out.rows_read) *
                              static_cast<double>(disk + mem) /
                              static_cast<double>(out.bytes_covered)
                        : static_cast<double>(out.rows_read) *
                              static_cast<double>(s) /
                              static_cast<double>(chosen.size());
    out.runs = chosen.size();
  }
  out.run_length = static_cast<int32_t>(std::lround(per_slot()));
  if (out.whole) {
    out.run_length = static_cast<int32_t>(
        std::lround(static_cast<double>(out.rows_read) / s));
  }
  out.avg_row_bytes =
      out.rows_read > 0 ? static_cast<int32_t>(res.bytes / out.rows_read) : 0;
  // Key order, the rows' own, for the correlation of each column's
  // order with it.
  return sm3::analyze_sort(
      out.rows, [](const sm3::sample_row_t &x, const sm3::sample_row_t &y) {
        return x.key < y.key;
      });
}

} // namespace

namespace sm3 {

namespace {

/*
 * The draws of floyd(), into out, in no order. check is called before each
 * draw: the draws end there with -1 if it does not return 0.
 */
template <typename F>
int floyd_draws(uint64_t n, uint64_t k, std::mt19937_64 &rng, F check,
                std::vector<uint64_t> &out) {
  k = std::min(k, n);
  std::unordered_set<uint64_t> s;
  s.reserve(k * 2);
  // Each j adds one number of 0..j: t if new, else j itself, which
  // no earlier step could have drawn.
  for (uint64_t j = n - k; j < n; j++) {
    if (0 != check()) {
      return -1;
    }
    std::uniform_int_distribution<uint64_t> d(0, j);
    uint64_t t = d(rng);
    s.insert(s.count(t) ? j : t);
  }
  out.assign(s.begin(), s.end());
  return 0;
}

} // namespace

/* Floyd's algorithm; see analyze.h. */
std::vector<uint64_t> floyd(uint64_t n, uint64_t k, std::mt19937_64 &rng) {
  std::vector<uint64_t> v;
  floyd_draws(n, k, rng, [] { return 0; }, v);
  std::sort(v.begin(), v.end());
  return v;
}

/* Floyd's algorithm, which an interrupt stops; see analyze.h. */
int floyd_or_stop(uint64_t n, uint64_t k, std::mt19937_64 &rng,
                  std::vector<uint64_t> &out) {
  if (0 != floyd_draws(n, k, rng, analyze_check_stop, out)) {
    return -1;
  }
  return analyze_sort(out, std::less<uint64_t>());
}

namespace {

/*
 * Add to h the values of column c of a row group with metadata meta: its
 * sketch in stats, or, for a column added since, its missing value.
 * usable is made false if the sketch was made of keys that another
 * version of the column's collation gave: it does not merge. Returns 0
 * or -1.
 */
int merge_sketch(sm3::table_t *table, int32_t c, const sm3::rg_meta_t &meta,
                 const sm3::rg_stats_t &stats, ty_hll_t &h, bool &usable) {
  const sm3::column_def_t &col = sm3::tbl_def(table).columns[c];
  // Both lists are in attnum order: look in log time.
  const auto cg = std::lower_bound(
      meta.cols.begin(), meta.cols.end(), c,
      [](const sm3::rg_col_t &x, int32_t a) { return x.attnum < a; });
  if (meta.cols.end() != cg && c == cg->attnum) {
    const std::string now(col.collation ? sm2::collation_version(col.collation)
                                        : "");
    const auto k =
        std::lower_bound(stats.sketches.begin(), stats.sketches.end(), c,
                         [](const auto &x, int32_t a) { return x.first < a; });
    if (now != cg->stats.key_version) {
      usable = false;
      return 0;
    }
    if (stats.sketches.end() == k || c != k->first ||
        0 != ty_hll_merge(&h,
                          reinterpret_cast<const uint8_t *>(k->second.data()),
                          k->second.size())) {
      return sm1::seterr(sm1::SM_ERR_CORRUPT,
                         "column store: a CG has no sketch, or a bad one");
    }
    return 0;
  }
  if (!col.missing.has_value()) {
    return 0;
  }
  // The missing value, whole: a varlena's data, with no header.
  std::string_view v = *col.missing;
  std::string full, key;
  if (col.type->len < 0) {
    if (sm2::varlena_is_toast(v)) {
      if (0 != sm3::tbl_fetch(table, v, full)) {
        return -1;
      }
      v = full;
    } else {
      v = sm2::varlena_payload(v);
    }
  }
  uint64_t hash = 0;
  if (0 !=
      sm2::cg_annex_key({col.type, col.typmod, col.collation}, v, key, hash)) {
    return -1;
  }
  ty_hll_add(&h, static_cast<uint32_t>(hash >> 32));
  return 0;
}

/*
 * Sample a column store table for want rows, from the stats keys of its
 * row groups (../COLSTATS_PLAN.md §3.4). No CG file is read, and the
 * values of the delta store are left out: a table with no row group
 * gives no rows. The row count is exact.
 * 1. List the row groups the transaction sees.
 * 2. Count each one's live rows: its rows less its deleted ones. Pass
 *    over one with none.
 * 3. Merge its sketches into those of the columns.
 * 4. Offer each row it stores that is not deleted to a reservoir of want
 *    rows. Its id is its place among the rows stored, in the order of
 *    the row groups and their rnos, which the correlation takes.
 * 5. Count the delta store's rows, and their bytes.
 * 6. Sort the rows by that id, and give each column's count.
 */
int sample_columnar(sm3::table_t *table, uint64_t want, std::mt19937_64 &rng,
                    sm3::sample_t &out) {
  const sm3::table_def_t &def = sm3::tbl_def(table);
  if (sm3::tbl_id_limit(table, out.rowno_limit) != 0) {
    return -1;
  }
  // 1. The row groups.
  std::vector<sm1::fileset_t> rgs;
  if (sm1::fileset_list(sm3::tbl_session(table)->sm1, def.storeid, rgs) != 0) {
    return -1;
  }
  // The columns' sketches, freed on the way out.
  const size_t ncols = def.columns.size();
  std::vector<ty_hll_t> sketches(ncols);
  std::vector<uint8_t> usable(ncols, 1);
  defer {
    for (ty_hll_t &h : sketches) {
      if (nullptr != h.reg) {
        ty_hll_free(&h);
      }
    }
  };
  for (size_t c = 0; c < ncols; c++) {
    if (!def.columns[c].dropped &&
        0 != ty_hll_init(&sketches[c], TY_CHUNK_SKETCH_WIDTH)) {
      return sm1::seterr(sm1::SM_ERR_NOMEM, ty_errmsg());
    }
  }
  reservoir_t res{out, want, rng};
  uint64_t rg_live = 0, place = 0;
  for (const sm1::fileset_t &f : rgs) {
    if (sm3::analyze_check_stop() != 0) {
      return -1;
    }
    // 2. Its live rows.
    sm3::rg_meta_t meta;
    std::vector<uint8_t> dead;
    uint32_t ndead = 0;
    if (sm3::rg_meta_decode(f.payload, meta) != 0 ||
        sm3::col_dead(table, f.rg_id, f.ver, meta.rows, dead, ndead) != 0) {
      return -1;
    }
    if (ndead >= meta.rows) {
      continue;
    }
    rg_live += meta.rows - ndead;
    sm3::rg_stats_t stats;
    if (sm3::col_stats(table, f.rg_id, f.ver, stats) != 0) {
      return -1;
    }
    // 3. Its sketches.
    for (size_t c = 0; c < ncols; c++) {
      bool ok = 0 != usable[c];
      if (def.columns[c].dropped || !ok) {
        continue;
      }
      if (merge_sketch(table, static_cast<int32_t>(c), meta, stats, sketches[c],
                       ok) != 0) {
        return -1;
      }
      usable[c] = ok;
    }
    // 4. Its rows.
    for (const auto &[rno, tuple] : stats.rows) {
      place++;
      if (rno >= dead.size() || !dead[rno]) {
        res.offer(place, {}, tuple);
      }
    }
    out.runs++;
  }
  // The rows stored give the width of the live ones.
  double bytes = out.rows_read > 0
                     ? static_cast<double>(res.bytes) * rg_live / out.rows_read
                     : 0;
  // 5. The delta store.
  if (sm3::col_open_hook) {
    sm3::col_open_hook();
  }
  sm3::scan_t *c = nullptr;
  if (sm3::tbl_scan_delta(table, c) != 0) {
    return -1;
  }
  std::unique_ptr<sm3::scan_t, decltype(&sm3::tbl_scanend)> guard(
      c, &sm3::tbl_scanend);
  uint64_t id = 0, delta = 0;
  std::string_view t;
  int rc;
  while ((rc = sm3::tbl_scannxt(c, id, t)) == 0) {
    delta++;
    bytes += static_cast<double>(t.size());
    if (sm3::analyze_check_stop() != 0) {
      return -1;
    }
  }
  if (rc < 0) {
    return -1;
  }
  // 6. The counts, and the rows' order.
  const uint64_t total = rg_live + delta;
  for (size_t k = 0; k < ncols; k++) {
    out.sketch.push_back(def.columns[k].dropped || !usable[k]
                             ? 0
                             : ty_hll_estimate(&sketches[k]));
  }
  out.rows_read = total;
  out.live_rows = static_cast<double>(total);
  out.rg_rows = static_cast<double>(rg_live);
  out.whole = out.rows.size() == total;
  out.avg_row_bytes = total > 0 ? static_cast<int32_t>(bytes / total) : 0;
  return sm3::analyze_sort(
      out.rows, [](const sm3::sample_row_t &x, const sm3::sample_row_t &y) {
        return x.id < y.id;
      });
}

} // namespace

/* Sample a table; see analyze.h. */
int sample_table(table_t *table, int32_t target, std::mt19937_64 &rng,
                 sample_t &out) {
  out = sample_t{};
  if (target < 1) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "analyze: a statistics target below 1");
  }
  const uint64_t want = rows_per_target * static_cast<uint64_t>(target);
  const table_def_t &def = tbl_def(table);
  // A column store table's sample reads its row groups, then its delta
  // store: at one snapshot, as a scan's opens (ISSUE.md 1.25).
  if (def.column_store) {
    return at_one_snapshot(tbl_session(table), [&] {
      return sample_columnar(table, want, rng, out);
    });
  }
  // A table with a primary key has no _ids (../ROWSTORE.md §2.2).
  if (std::any_of(def.indexes.begin(), def.indexes.end(),
                  [](const index_def_t &x) { return x.primary; })) {
    return sample_by_key(table, want, rng, out);
  }
  uint64_t n = 0;
  if (tbl_id_limit(table, n) != 0) {
    return -1;
  }
  out.rowno_limit = n;
  if (n == 0) {
    out.whole = true;
    return 0;
  }

  // 1. The pilot: single _ids, for the live fraction and width.
  uint64_t m = std::min(rows_per_target, n);
  std::vector<run_t> pilot;
  for (uint64_t r : floyd(n, m, rng)) {
    pilot.push_back({r + 1, r + 1});
  }
  uint64_t live0 = 0, bytes0 = 0;
  if (read_runs(table, n, pilot, [&](uint64_t, std::string_view t) {
        live0++;
        bytes0 += t.size();
      }) != 0) {
    return -1;
  }

  // 2. The run length: run_bytes of rows at the pilot's width; a
  // pilot that found nothing live gives single _ids.
  uint64_t w0 = live0 > 0 ? std::max<uint64_t>(1, bytes0 / live0) : run_bytes;
  uint64_t b = std::min(n, std::max<uint64_t>(1, run_bytes / w0));
  out.run_length = static_cast<int32_t>(b);

  // 3. The slots, and how many of them the budget allows read.
  uint64_t slots = (n + b - 1) / b;
  uint64_t max_slots =
      std::min(slots, std::max<uint64_t>(1, budget_factor * want / b));
  // Dividing by the live fraction is the sparse-table rule; none
  // found live is taken as fewer than one in the pilot.
  double f0 = live0 > 0 ? static_cast<double>(live0) / m : 1.0 / (m + 1);
  uint64_t k = static_cast<uint64_t>(
      std::ceil(1.2 * static_cast<double>(want) / (b * f0)));
  k = std::clamp<uint64_t>(k, 1, max_slots);

  // 4. The runs, k slots by Floyd, and more while the rows fall
  // short and the budget lasts. A reservoir (Algorithm R) keeps a
  // uniform want of every row read.
  reservoir_t res{out, want, rng};
  auto keep = [&](uint64_t id, std::string_view t) { res.offer(id, {}, t); };
  std::unordered_set<uint64_t> chosen;
  std::vector<uint64_t> next;
  // A table the budget covers is read whole, as one run: every row is
  // then in the reservoir's draw, not only those of k runs, so a column
  // that follows the _ids is not estimated from a few clusters.
  if (max_slots == slots) {
    if (0 != read_runs(table, n, {{1, n}}, keep)) {
      return -1;
    }
    out.runs = slots;
    out.ids_covered = n;
  } else if (0 != floyd_or_stop(slots, k, rng, next)) {
    return -1;
  }
  while (!next.empty()) {
    std::vector<run_t> runs;
    for (uint64_t s : next) {
      if (0 != analyze_check_stop()) {
        return -1;
      }
      chosen.insert(s);
      uint64_t first = s * b + 1;
      uint64_t last = std::min(n, first + b - 1);
      runs.push_back({first, last});
      out.ids_covered += last - first + 1;
    }
    out.runs += runs.size();
    // A cursor a round, since this round's slots fall among the last.
    if (read_runs(table, n, runs, keep) != 0) {
      return -1;
    }
    uint64_t left = max_slots - chosen.size();
    if (out.rows_read >= want || left == 0) {
      break;
    }
    // Short: as many more slots as the live fraction found says.
    double f = out.rows_read > 0 ? static_cast<double>(out.rows_read) /
                                       static_cast<double>(out.ids_covered)
                                 : 1.0 / (out.ids_covered + 1);
    uint64_t more = static_cast<uint64_t>(
        std::ceil(1.2 * static_cast<double>(want - out.rows_read) / (b * f)));
    if (0 != more_slots(slots, chosen, std::clamp<uint64_t>(more, 1, left), rng,
                        next)) {
      return -1;
    }
  }

  // 5. The row count: exact if every _id was covered, else the
  // live fraction of what was, times N.
  out.whole = out.ids_covered == n;
  out.live_rows = out.whole ? static_cast<double>(out.rows_read)
                            : static_cast<double>(out.rows_read) *
                                  static_cast<double>(n) /
                                  static_cast<double>(out.ids_covered);
  out.avg_row_bytes =
      out.rows_read > 0 ? static_cast<int32_t>(res.bytes / out.rows_read) : 0;
  // Rowno order, for the correlation of each column's order with it.
  return analyze_sort(
      out.rows,
      [](const sample_row_t &x, const sample_row_t &y) { return x.id < y.id; });
}

} // namespace sm3
