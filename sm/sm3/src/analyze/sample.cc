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
 * size.
 */

#include "../colstore/colstore.h"
#include "analyze.h"
#include "sm0_defer.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string_view>
#include <unordered_set>

namespace {

/* The bytes of a PostgreSQL page, whose rows a run is as many as. */
constexpr uint64_t page_bytes = 8192;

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
 */
std::vector<uint64_t> more_slots(uint64_t slots,
                                 const std::unordered_set<uint64_t> &chosen,
                                 uint64_t k, std::mt19937_64 &rng) {
  std::vector<uint64_t> out;
  if ((chosen.size() + k) * 2 > slots) {
    // Few slots: the budget bounds them, so listing them is cheap.
    std::vector<uint64_t> left;
    for (uint64_t s = 0; s < slots; s++) {
      if (!chosen.count(s)) {
        left.push_back(s);
      }
    }
    for (uint64_t i : sm3::floyd(left.size(), k, rng)) {
      out.push_back(left[i]);
    }
    return out;
  }
  std::unordered_set<uint64_t> drawn;
  std::uniform_int_distribution<uint64_t> d(0, slots - 1);
  while (drawn.size() < k) {
    uint64_t s = d(rng);
    if (!chosen.count(s)) {
      drawn.insert(s);
    }
  }
  out.assign(drawn.begin(), drawn.end());
  std::sort(out.begin(), out.end());
  return out;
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
    }
    if (rc < 0) {
      return -1;
    }
    out.whole = true;
    out.live_rows = static_cast<double>(out.rows_read);
    out.runs = s;
  } else {
    // 3. More slots by Floyd while the rows fall short and the
    // budget lasts, as many as the rows a slot says.
    while (out.rows_read < want && chosen.size() < max_slots) {
      uint64_t more = static_cast<uint64_t>(std::ceil(
          1.2 * static_cast<double>(want - out.rows_read) / per_slot()));
      next = more_slots(
          s, chosen, std::clamp<uint64_t>(more, 1, max_slots - chosen.size()),
          rng);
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
  std::sort(out.rows.begin(), out.rows.end(),
            [](const sm3::sample_row_t &x, const sm3::sample_row_t &y) {
              return x.key < y.key;
            });
  return 0;
}

} // namespace

namespace sm3 {

/* Floyd's algorithm; see analyze.h. */
std::vector<uint64_t> floyd(uint64_t n, uint64_t k, std::mt19937_64 &rng) {
  k = std::min(k, n);
  std::unordered_set<uint64_t> s;
  s.reserve(k * 2);
  // Each j adds one number of 0..j: t if new, else j itself, which
  // no earlier step could have drawn.
  for (uint64_t j = n - k; j < n; j++) {
    std::uniform_int_distribution<uint64_t> d(0, j);
    uint64_t t = d(rng);
    s.insert(s.count(t) ? j : t);
  }
  std::vector<uint64_t> v(s.begin(), s.end());
  std::sort(v.begin(), v.end());
  return v;
}

namespace {

/* The most row groups a sample of a column store table reads. */
constexpr uint64_t sample_rgs = 100;

/* A row group's range of values of a column, and its distinct count. */
struct range_t {
  const std::string *min, *max;
  uint32_t distinct;
};

/*
 * The distinct values that row groups' ranges say a column has, at least:
 * 0 for none. A range holds its row group's distinct values, so ranges
 * apart hold values apart, and their counts add up. A range that
 * overlaps another may share its values with it: choose the ranges
 * that are apart, and give the most (dg issues 64 and 73).
 * 1. Sort the ranges by max, then min.
 * 2. For each range, in that order, the most that a choice of ranges
 *    that ends with it gives is its count, plus the most of a choice
 *    that ends below its min. A choice that ends at its min touches it:
 *    it shares that value at most, so it gives one less.
 * 3. A choice ends at a range's max. Keep, for each max, the most of a
 *    choice that ends there, and the most of one that ends at or below
 *    it; a binary search finds both for a min.
 * 4. The most of all the choices is a floor, and counts no value twice.
 */
double clustered_distinct(std::vector<range_t> &ranges) {
  if (ranges.empty()) {
    return 0;
  }
  // 1. By max, then min.
  std::sort(ranges.begin(), ranges.end(),
            [](const range_t &a, const range_t &b) {
              const int c = a.max->compare(*b.max);
              return 0 != c ? c < 0 : a.min->compare(*b.min) < 0;
            });
  // The choices that end at a max: the most there, and at or below it.
  struct end_t {
    const std::string *max;
    double here, upto;
  };
  std::vector<end_t> ends;
  for (const range_t &r : ranges) {
    // 2. The first max at or above this min: those before it end below.
    const auto it = std::lower_bound(ends.begin(), ends.end(), r,
                                     [](const end_t &e, const range_t &x) {
                                       return e.max->compare(*x.min) < 0;
                                     });
    double before = it == ends.begin() ? 0 : std::prev(it)->upto;
    if (ends.end() != it && 0 == it->max->compare(*r.min)) {
      before = std::max(before, it->here - 1);
    }
    const double count = r.distinct + before;
    // 3. Record it.
    if (!ends.empty() && 0 == ends.back().max->compare(*r.max)) {
      ends.back().here = std::max(ends.back().here, count);
      ends.back().upto = std::max(ends.back().upto, count);
    } else {
      ends.push_back(
          {r.max, count, std::max(count, ends.empty() ? 0 : ends.back().upto)});
    }
  }
  // 4. The most.
  return ends.back().upto;
}

/*
 * The distinct values of the column attnum, from the RG keys of the row
 * groups that have live rows (../COLSTORE.md §12.1): 0 if they cannot say.
 * They can when the column is clustered, its row groups' ranges of values
 * apart, as a column that grows with the _id is. No file is read.
 * 1. Take each row group's min, max and distinct count of the column.
 *    NaN and the infinities are in the count and not in the range:
 *    leave them out of it, and note which the row groups have. A dead
 *    row takes at most one value from the count: take off the row
 *    group's dead rows, but keep one value for a row group with more
 *    rows of a finite value than dead rows. Note a special value of a
 *    row group with more rows of it than dead rows. Give up, with 0,
 *    if one has no min or has a cut min or max: a long text's. The
 *    range of a row group with a dead row is as wide as its rows once
 *    were: it holds the values that are left, and more room.
 * 2. Count the distinct values of the ranges (clustered_distinct).
 * 3. The distinct values are that, plus one for each special value the
 *    row groups have, even when no range has a finite value (dg issue
 *    72).
 */
double rg_distinct_of(const std::vector<sm3::rg_meta_t> &metas,
                      const std::vector<uint64_t> &live, int32_t attnum) {
  // 1. The ranges.
  std::vector<range_t> ranges;
  bool nan = false, pos_inf = false, neg_inf = false;
  for (size_t i = 0; i < metas.size(); i++) {
    if (0 == live[i]) {
      continue;
    }
    // The CGs are in attnum order, the _id CG first: look in log time.
    const std::vector<sm3::rg_col_t> &cols = metas[i].cols;
    const auto col = std::lower_bound(
        cols.begin(), cols.end(), attnum,
        [](const sm3::rg_col_t &c, int32_t a) { return c.attnum < a; });
    if (cols.end() == col || attnum != col->attnum) {
      return 0;
    }
    const sm2::cg_stats_t &st = col->stats;
    const uint64_t dead = metas[i].rows - live[i];
    // A special value is live if the group has more rows of it than
    // dead rows, or none dead. A count of 0 under its flag is unknown:
    // a chunk written before the counts (dg issue 65).
    nan = nan || (st.has_nan && (0 == dead || st.nan_rows > dead));
    pos_inf =
        pos_inf || (st.has_pos_inf && (0 == dead || st.pos_inf_rows > dead));
    neg_inf =
        neg_inf || (st.has_neg_inf && (0 == dead || st.neg_inf_rows > dead));
    const uint32_t specials = st.has_nan + st.has_pos_inf + st.has_neg_inf;
    const uint64_t counted =
        st.distinct > specials ? st.distinct - specials : 0;
    // Each dead row takes at most one value. The group has a finite
    // value if its finite rows, not null and not special, are more
    // than its dead rows (dg issues 59 and 65). They are known if
    // every special value has its count.
    const bool known = (!st.has_nan || st.nan_rows > 0) &&
                       (!st.has_pos_inf || st.pos_inf_rows > 0) &&
                       (!st.has_neg_inf || st.neg_inf_rows > 0);
    const uint64_t special_rows =
        uint64_t{st.nan_rows} + st.pos_inf_rows + st.neg_inf_rows;
    const uint64_t not_finite = st.nulls + special_rows;
    const bool has_finite = known && metas[i].rows > not_finite &&
                            metas[i].rows - not_finite > dead;
    const uint32_t finite = counted > dead ? counted - dead : has_finite;
    if (0 == finite) {
      continue;
    }
    if (st.min.empty() || st.min_cut || st.max_cut) {
      return 0;
    }
    ranges.push_back({&st.min, &st.max, finite});
  }
  // 2. and 3. The count.
  return clustered_distinct(ranges) + nan + pos_inf + neg_inf;
}

/*
 * Sample a column store table for want rows (../COLSTORE.md §12.1):
 * many row groups, few rows from each, as a row group's rows were
 * inserted together and are alike. The row count is exact.
 * 1. List the row groups the transaction sees, and count each one's
 *    live rows: its rows less its delete markers. No file is read.
 *    From their RG keys, count each column's distinct values if the
 *    column is clustered (rg_distinct_of).
 * 2. Read the delta store whole, into a reservoir of want rows. The
 *    sealer keeps it at about a row group's rows.
 * 3. Split want between the row groups and the delta store, by their
 *    live rows.
 * 4. Choose up to sample_rgs row groups by Floyd's algorithm. Read
 *    each, and keep a reservoir of the row groups' share, in
 *    proportion to its live rows.
 * 5. Keep the delta store's share of its reservoir, at random.
 * 6. Sort the rows by _id, as a row store table's sample is.
 */
int sample_columnar(sm3::table_t *table, uint64_t want, std::mt19937_64 &rng,
                    sm3::sample_t &out) {
  const sm3::table_def_t &def = sm3::tbl_def(table);
  if (sm3::tbl_id_limit(table, out.rowno_limit) != 0) {
    return -1;
  }
  // 1. The row groups, and their live rows.
  std::vector<sm1::fileset_t> rgs;
  if (sm1::fileset_list(sm3::tbl_session(table)->sm1, def.storeid, rgs) != 0) {
    return -1;
  }
  std::vector<sm3::rg_meta_t> metas(rgs.size());
  std::vector<uint64_t> live(rgs.size());
  uint64_t rg_live = 0;
  for (size_t i = 0; i < rgs.size(); i++) {
    std::vector<bool> dead;
    uint32_t ndead = 0, markers = 0;
    if (sm3::rg_meta_decode(rgs[i].payload, metas[i]) != 0 ||
        sm3::col_dead(table, rgs[i].rg_id, rgs[i].ver, metas[i].rows, dead,
                      ndead, markers) != 0) {
      return -1;
    }
    live[i] = metas[i].rows - std::min<uint64_t>(ndead, metas[i].rows);
    rg_live += live[i];
  }
  // 2. The delta store, whole.
  sm3::sample_t delta;
  reservoir_t dres{delta, want, rng};
  sm3::scan_t *c = nullptr;
  if (sm3::tbl_scan_delta(table, c) != 0) {
    return -1;
  }
  std::unique_ptr<sm3::scan_t, decltype(&sm3::tbl_scanend)> guard(
      c, &sm3::tbl_scanend);
  uint64_t id = 0;
  std::string_view t;
  int rc;
  while ((rc = sm3::tbl_scannxt(c, id, t)) == 0) {
    dres.offer(id, {}, t);
  }
  if (rc < 0) {
    return -1;
  }
  guard.reset();
  // 3. The split of want.
  const uint64_t total = rg_live + delta.rows_read;
  const uint64_t want_delta = total > 0 ? want * delta.rows_read / total : 0;
  const uint64_t want_rg = want - want_delta;
  // The distinct values the RG keys say, for what a sample of row
  // groups cannot see (dg issue 37). A sample of every row sees them
  // all: the budget covers the rows and every row group is read (dg
  // issue 56). This comes before the reads, which take the row groups'
  // metas.
  if (total > want || rgs.size() > sample_rgs) {
    for (size_t c = 0; c < def.columns.size(); c++) {
      out.rg_distinct.push_back(
          def.columns[c].dropped
              ? 0
              : rg_distinct_of(metas, live, static_cast<int32_t>(c)));
    }
  }
  // 4. The row groups chosen, and a reservoir of each.
  uint64_t bytes = 0;
  std::vector<uint64_t> pick =
      sm3::floyd(rgs.size(), std::min<uint64_t>(sample_rgs, rgs.size()), rng);
  uint64_t pick_live = 0;
  for (uint64_t i : pick) {
    pick_live += live[i];
  }
  const size_t ncols = def.columns.size();
  std::vector<sm2::datum_t> values(ncols);
  std::unique_ptr<bool[]> isnull(new bool[ncols]);
  std::string tuple;
  for (uint64_t i : pick) {
    if (live[i] == 0) {
      continue;
    }
    sm3::sample_t one;
    reservoir_t res{one, (want_rg * live[i] + pick_live - 1) / pick_live, rng};
    sm3::rg_read_t r;
    defer { sm3::rg_read_close(r); };
    if (sm3::rg_read_open(table, rgs[i].rg_id, rgs[i].ver, std::move(metas[i]),
                          {}, r) != 0) {
      return -1;
    }
    while ((rc = sm3::rg_read_next(table, r, id, values,
                                   std::span<bool>(isnull.get(), ncols))) ==
           0) {
      if (sm2::tup_encode(def.desc, values,
                          std::span<const bool>(isnull.get(), ncols),
                          tuple) != 0) {
        return -1;
      }
      res.offer(id, {}, tuple);
    }
    if (rc < 0) {
      return -1;
    }
    out.runs++;
    out.rows_read += one.rows_read;
    bytes += res.bytes;
    for (sm3::sample_row_t &row : one.rows) {
      out.rows.push_back(std::move(row));
    }
  }
  // 5. The delta store's share.
  std::shuffle(delta.rows.begin(), delta.rows.end(), rng);
  delta.rows.resize(std::min<uint64_t>(delta.rows.size(), want_delta));
  for (sm3::sample_row_t &row : delta.rows) {
    out.rows.push_back(std::move(row));
  }
  out.rows_read += delta.rows_read;
  bytes += dres.bytes;
  // 6. The counts, and _id order.
  out.live_rows = static_cast<double>(total);
  out.whole = out.rows.size() == total;
  out.avg_row_bytes =
      out.rows_read > 0 ? static_cast<int32_t>(bytes / out.rows_read) : 0;
  std::sort(out.rows.begin(), out.rows.end(),
            [](const sm3::sample_row_t &x, const sm3::sample_row_t &y) {
              return x.id < y.id;
            });
  return 0;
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
  if (def.column_store) {
    return sample_columnar(table, want, rng, out);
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

  // 2. The run length: an 8 KB page's rows at the pilot's width; a
  // pilot that found nothing live gives single _ids.
  uint64_t w0 = live0 > 0 ? std::max<uint64_t>(1, bytes0 / live0) : page_bytes;
  uint64_t b = std::min(n, std::max<uint64_t>(1, page_bytes / w0));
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
  // A table the budget covers is read whole: every row is then in
  // the reservoir's draw, not only those of k runs, so a column
  // that follows the _ids is not estimated from a few clusters.
  if (max_slots == slots) {
    k = slots;
  }

  // 4. The runs, k slots by Floyd, and more while the rows fall
  // short and the budget lasts. A reservoir (Algorithm R) keeps a
  // uniform want of every row read.
  reservoir_t res{out, want, rng};
  auto keep = [&](uint64_t id, std::string_view t) { res.offer(id, {}, t); };
  std::unordered_set<uint64_t> chosen;
  std::vector<uint64_t> next = floyd(slots, k, rng);
  while (!next.empty()) {
    std::vector<run_t> runs;
    for (uint64_t s : next) {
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
    next = more_slots(slots, chosen, std::clamp<uint64_t>(more, 1, left), rng);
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
  std::sort(
      out.rows.begin(), out.rows.end(),
      [](const sample_row_t &x, const sample_row_t &y) { return x.id < y.id; });
  return 0;
}

} // namespace sm3
