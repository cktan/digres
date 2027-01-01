/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * colstore.cc -- a column store table's row groups (../../COLSTORE.md
 * §4, §9.2, §12): their RG keys, filter keys and stats keys, the files
 * of their CGs through sm1's file sets, built from rows and read back.
 */

#include "colstore.h"

#include "../analyze/analyze.h"

#include "sm0_codec.h"
#include "sm0_crc.h"
#include "sm0_defer.h"
#include "ty_vec.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace {

/* The version of an RG key's value. */
constexpr uint32_t rg_meta_version = 3;

/* The version of a stats key's value. */
constexpr uint32_t rg_stats_version = 2;

/* The length of a null value in a stored row. */
constexpr uint16_t rg_row_null = 0xffff;

/* "row group rg_id version ver", for a message. */
std::string rg_ver_name(uint64_t rg_id, uint32_t ver) {
  return "row group " + std::to_string(rg_id) + " version " +
         std::to_string(ver);
}

/* Fail with SM_ERR_CORRUPT: what is wrong with a row group. */
int corrupt(const std::string &what) {
  return sm1::seterr(sm1::SM_ERR_CORRUPT, "column store: " + what);
}

/* Append v as two bytes, big-endian, as a relid is. */
void put_be16(std::string &k, uint16_t v) {
  k.push_back(static_cast<char>(v >> 8));
  k.push_back(static_cast<char>(v & 0xFF));
}

/* Append a row group's version: its rg_id, big-endian, then ver's byte. */
void put_rg_ver(std::string &k, uint64_t rg_id, uint32_t ver) {
  sm0::put_be64(k, rg_id);
  k.push_back(static_cast<char>(ver));
}

/* The key of a filter: relid, rg_id, ver, and the column, _id's 0. */
std::string filter_key(uint64_t rg_id, uint32_t ver, int32_t attnum) {
  std::string k;
  put_be16(k, sm3::filter_relid);
  put_rg_ver(k, rg_id, ver);
  put_be16(k, static_cast<uint16_t>(attnum + 1));
  return k;
}

} // namespace

/* The key of a version's deletes entry; see colstore.h. */
std::string sm3::deletes_key(uint64_t rg_id, uint32_t ver) {
  std::string k;
  put_be16(k, sm3::deletes_relid);
  put_rg_ver(k, rg_id, ver);
  return k;
}

/* The lock-table name of a row group; see colstore.h. */
std::string sm3::rg_lock_key(uint64_t rg_id) {
  std::string k;
  put_be16(k, sm3::rglock_relid);
  sm0::put_be64(k, rg_id);
  return k;
}

namespace {

/* The int8 datum bytes of _id id, as sm2 lays an int8 out. */
std::string id_bytes(uint64_t id) {
  std::string d(8, '\0');
  memcpy(d.data(), &id, 8);
  return d;
}

/* Append a 32-bit length, then the bytes of s. */
void put_str(std::string &out, std::string_view s) {
  sm0::put_be32(out, static_cast<uint32_t>(s.size()));
  out.append(s.data(), s.size());
}

} // namespace

namespace sm3 {

/* The key of a version's statistics; see colstore.h. */
std::string rg_stats_key(uint64_t rg_id, uint32_t ver) {
  std::string k;
  put_be16(k, sm3::stats_relid);
  put_rg_ver(k, rg_id, ver);
  return k;
}

/* A datum_t of type for its bytes b; see colstore.h. */
sm2::datum_t to_datum(const sm2::type_t *type, std::string_view b) {
  if (!type->byval) {
    return reinterpret_cast<sm2::datum_t>(b.data());
  }
  // A by-value datum is sign-extended, as sm2.h says.
  switch (b.size()) {
  case 1:
    return static_cast<sm2::datum_t>(static_cast<unsigned char>(b[0]));
  case 2: {
    int16_t v;
    memcpy(&v, b.data(), 2);
    return sm2::datum_from_int16(v);
  }
  case 4: {
    int32_t v;
    memcpy(&v, b.data(), 4);
    return sm2::datum_from_int32(v);
  }
  default: {
    uint64_t v = 0;
    memcpy(&v, b.data(), std::min<size_t>(8, b.size()));
    return static_cast<sm2::datum_t>(v);
  }
  }
}

/* The file name of attnum's CG; see colstore.h. */
std::string rg_file_name(int32_t attnum) {
  return attnum < 0 ? std::string(rg_id_name) : std::to_string(attnum);
}

/* Encode an RG key's value; see colstore.h. */
int rg_meta_encode(const rg_meta_t &meta, std::string &out) {
  out.clear();
  sm0::put_be32(out, rg_meta_version);
  sm0::put_be32(out, meta.rows);
  sm0::put_be64(out, meta.id_min);
  sm0::put_be64(out, meta.id_max);
  sm0::put_be32(out, static_cast<uint32_t>(meta.cols.size()));
  for (const rg_col_t &c : meta.cols) {
    sm0::put_be32(out, static_cast<uint32_t>(c.attnum));
    sm0::put_be64(out, c.size);
    sm0::put_be32(out, c.crc);
    std::string st;
    if (sm2::cg_stats_encode(c.stats, st) != 0) {
      return -1;
    }
    put_str(out, st);
  }
  sm0::put_be32(out, meta.rows0);
  put_str(out, meta.dropped);
  sm0::put_be64(out, meta.annex_bytes);
  return 0;
}

/* Decode an RG key's value; see colstore.h. */
int rg_meta_decode(std::string_view in, rg_meta_t &meta,
                   const std::vector<uint8_t> *want) {
  meta = rg_meta_t();
  if (in.size() < 28 || sm0::get_be32(in.data()) != rg_meta_version) {
    return corrupt("an RG key's value is cut short, or of another version");
  }
  meta.rows = sm0::get_be32(in.data() + 4);
  meta.id_min = sm0::get_be64(in.data() + 8);
  meta.id_max = sm0::get_be64(in.data() + 16);
  uint32_t n = sm0::get_be32(in.data() + 24);
  in.remove_prefix(28);
  // Each column takes 20 bytes or more: n is checked as they are read.
  meta.cols.reserve(std::min<size_t>(n, in.size() / 20));
  for (uint32_t i = 0; i < n; i++) {
    if (in.size() < 20) {
      return corrupt("an RG key's column is cut short");
    }
    rg_col_t c;
    c.attnum = static_cast<int32_t>(sm0::get_be32(in.data()));
    c.size = sm0::get_be64(in.data() + 4);
    c.crc = sm0::get_be32(in.data() + 12);
    uint32_t len = sm0::get_be32(in.data() + 16);
    in.remove_prefix(20);
    if (in.size() < len) {
      return corrupt("an RG key's statistics are cut short");
    }
    std::string_view st = in.substr(0, len);
    const bool wanted =
        !want || c.attnum < 0 ||
        (static_cast<size_t>(c.attnum) < want->size() && (*want)[c.attnum]);
    if (wanted && sm2::cg_stats_decode(st, c.stats) != 0) {
      return -1;
    }
    in.remove_prefix(len);
    meta.cols.push_back(std::move(c));
  }
  if (in.size() < 8) {
    return corrupt("an RG key's dropped rows are cut short");
  }
  meta.rows0 = sm0::get_be32(in.data());
  uint32_t dl = sm0::get_be32(in.data() + 4);
  in.remove_prefix(8);
  if (in.size() < dl) {
    return corrupt("an RG key's dropped rows are cut short");
  }
  meta.dropped.assign(in.data(), dl);
  in.remove_prefix(dl);
  if (in.size() != 8) {
    return corrupt("an RG key's annex bytes are cut short");
  }
  meta.annex_bytes = sm0::get_be64(in.data());
  return 0;
}

/*
 * Encode a stats key's value; see colstore.h. Its layout: the format
 * version; the count of sketches, and for each be16(attnum),
 * be16(length) and its bytes; the count of rows, and for each be32(rno),
 * be32(length) and its values (rg_row_next).
 */
void rg_stats_encode(const rg_stats_t &stats, std::string &out) {
  out.clear();
  sm0::put_be32(out, rg_stats_version);
  sm0::put_be32(out, static_cast<uint32_t>(stats.sketches.size()));
  for (const auto &[attnum, sketch] : stats.sketches) {
    put_be16(out, static_cast<uint16_t>(attnum));
    put_be16(out, static_cast<uint16_t>(sketch.size()));
    out.append(sketch);
  }
  sm0::put_be32(out, static_cast<uint32_t>(stats.rows.size()));
  for (const auto &[rno, tuple] : stats.rows) {
    sm0::put_be32(out, rno);
    put_str(out, tuple);
  }
}

/* Read the next value of a stored row; see colstore.h. */
int rg_row_next(rg_row_cursor_t &cur, std::string_view &b, bool &null,
                bool &absent) {
  b = {};
  null = false;
  absent = cur.rest.empty();
  if (absent) {
    return 0;
  }
  const char *cut = "a stored row of a stats key is cut short";
  if (cur.rest.size() < 2) {
    return corrupt(cut);
  }
  const uint32_t len =
      static_cast<uint32_t>(static_cast<unsigned char>(cur.rest[0])) << 8 |
      static_cast<unsigned char>(cur.rest[1]);
  cur.rest.remove_prefix(2);
  if (rg_row_null == len) {
    null = true;
    return 0;
  }
  if (cur.rest.size() < len) {
    return corrupt(cut);
  }
  b = cur.rest.substr(0, len);
  cur.rest.remove_prefix(len);
  return 0;
}

/* Decode a stats key's value; see colstore.h. */
int rg_stats_decode(std::string_view in, rg_stats_t &stats) {
  stats = rg_stats_t();
  const char *cut = "a stats key's value is cut short";
  if (in.size() < 8 || sm0::get_be32(in.data()) != rg_stats_version) {
    return corrupt("a stats key's value is cut short, or of another version");
  }
  uint32_t n = sm0::get_be32(in.data() + 4);
  in.remove_prefix(8);
  // Two bytes at p, big-endian.
  auto be16 = [](const char *p) {
    return static_cast<uint32_t>(static_cast<unsigned char>(p[0])) << 8 |
           static_cast<unsigned char>(p[1]);
  };
  for (uint32_t i = 0; i < n; i++) {
    if (in.size() < 4 || in.size() - 4 < be16(in.data() + 2)) {
      return corrupt(cut);
    }
    const uint32_t len = be16(in.data() + 2);
    stats.sketches.emplace_back(be16(in.data()), in.substr(4, len));
    in.remove_prefix(4 + len);
  }
  if (in.size() < 4) {
    return corrupt(cut);
  }
  n = sm0::get_be32(in.data());
  in.remove_prefix(4);
  for (uint32_t i = 0; i < n; i++) {
    if (in.size() < 8 || in.size() - 8 < sm0::get_be32(in.data() + 4)) {
      return corrupt(cut);
    }
    const uint32_t len = sm0::get_be32(in.data() + 4);
    stats.rows.emplace_back(sm0::get_be32(in.data()), in.substr(8, len));
    in.remove_prefix(8 + len);
  }
  return in.empty() ? 0 : corrupt("a stats key's value is too long");
}

/* Read a version's stats key; see colstore.h. */
int col_stats(table_t *table, uint64_t rg_id, uint32_t ver, rg_stats_t &stats) {
  std::string_view d;
  const int r = sm1::read(tbl_session(table)->sm1, tbl_def(table).storeid,
                          rg_stats_key(rg_id, ver), d);
  if (0 != r) {
    return r < 0 ? -1 : corrupt("no stats key of " + rg_ver_name(rg_id, ver));
  }
  return rg_stats_decode(d, stats);
}

/* Map an rno to another version; see colstore.h. */
bool rg_map_rno(const rg_meta_t &from, uint32_t rno, const rg_meta_t &to,
                uint32_t &out) {
  // 1. To version 0: the rno-th row of version 0 not in from's
  //    dropped set.
  uint32_t rno0 = rno;
  if (from.rows0 != 0) {
    uint32_t k = 0;
    rno0 = UINT32_MAX;
    for (uint32_t i = 0; i < from.rows0; i++) {
      if (validmap_test(from.dropped, i)) {
        continue;
      }
      if (k++ == rno) {
        rno0 = i;
        break;
      }
    }
    if (rno0 == UINT32_MAX) {
      return false;
    }
  }
  // 2. Not in to, if to dropped it; else past to's dropped rows below.
  if (to.rows0 == 0) {
    out = rno0;
    return true;
  }
  if (validmap_test(to.dropped, rno0)) {
    return false;
  }
  uint32_t below = 0;
  for (uint32_t i = 0; i < rno0; i++) {
    below += validmap_test(to.dropped, i) ? 1 : 0;
  }
  out = rno0 - below;
  return true;
}

/* Begin building row groups; see colstore.h. */
void rg_build_begin(rg_build_t &b, table_t *table) {
  b = rg_build_t();
  b.table = table;
  size_t n = tbl_def(table).columns.size();
  b.vals.resize(n);
  b.nulls.resize(n);
  b.keys.resize(n);
  b.hashes.resize(n);
}

/*
 * Add a row; see colstore.h.
 * 1. The first row of a new row group draws its rg_id: an annex
 *    pointer names it.
 * 2. Each value: a pointer, to TOAST or to an annex, is read back
 *    whole.
 * 3. One past col_max_value goes to the annex, and the row group
 *    holds its annex pointer, with its key and hash for the CG.
 * 4. Else the row group holds the value.
 */
int rg_build_add(rg_build_t &b, uint64_t id,
                 std::span<const sm2::datum_t> values,
                 std::span<const bool> isnull) {
  const table_def_t &def = tbl_def(b.table);
  sm1::session_t *s = tbl_session(b.table)->sm1;
  // 1. The rg_id.
  if (b.ids.empty() && 0 == b.rg_id &&
      sm1::nextseq(s, rg_seq_name(def.oid), b.rg_id) != 0) {
    return -1;
  }
  for (size_t i = 0; i < def.columns.size(); i++) {
    const column_def_t &c = def.columns[i];
    bool null = c.dropped || i >= isnull.size() || isnull[i];
    b.nulls[i].push_back(null);
    b.keys[i].emplace_back();
    b.hashes[i].push_back(0);
    if (null) {
      b.vals[i].emplace_back();
      continue;
    }
    std::string_view bytes;
    if (sm2::datum_bytes(c.type, c.typmod, values[i], bytes) != 0) {
      return -1;
    }
    if (c.type->len >= 0) {
      b.vals[i].emplace_back(bytes);
      b.bytes += bytes.size();
      continue;
    }
    // 2. Whole: tbl_fetch gives a pointer's value with no header.
    std::string full;
    std::string_view value = sm2::varlena_payload(bytes);
    const bool pointer = sm2::varlena_is_toast(bytes);
    if (pointer) {
      if (tbl_fetch(b.table, bytes, full) != 0) {
        return -1;
      }
      value = full;
    }
    // 3. Annexed.
    if (value.size() > col_max_value) {
      if (!b.annex.append) {
        b.annex = sm2::annex_writer(s, def.storeid, b.rg_id, b.ver);
      }
      std::string ptr;
      if (sm2::annex_add(b.annex, value, ptr) != 0 ||
          sm2::cg_annex_key({c.type, c.typmod, c.collation}, value,
                            b.keys[i].back(), b.hashes[i].back()) != 0) {
        return -1;
      }
      b.vals[i].push_back(std::move(ptr));
      b.bytes += sm2::annex_ptr_len;
      b.annexed += value.size();
      continue;
    }
    // 4. In place.
    b.vals[i].push_back(pointer ? sm2::make_varlena(value)
                                : std::string(bytes));
    b.bytes += b.vals[i].back().size();
  }
  b.ids.push_back(id);
  b.bytes += sizeof(uint64_t);
  return 0;
}

/* Whether a row group is full; see colstore.h. */
bool rg_build_full(const rg_build_t &b) {
  const catalog_t *cat = tbl_session(b.table)->cat;
  return b.ids.size() >= rg_rows(cat) || b.bytes >= rg_bytes(cat) ||
         b.bytes + b.annexed >= rg_total_bytes(cat);
}

/* The bytes a row takes in a row group; see colstore.h. */
int row_bytes(const table_def_t &def, std::span<const sm2::datum_t> values,
              std::span<const bool> isnull, uint64_t &bytes, uint64_t &total) {
  bytes = sizeof(uint64_t);
  total = 0;
  for (size_t i = 0; i < def.columns.size() && i < values.size(); i++) {
    const column_def_t &c = def.columns[i];
    if (c.dropped || (i < isnull.size() && isnull[i])) {
      continue;
    }
    std::string_view v;
    if (sm2::datum_bytes(c.type, c.typmod, values[i], v) != 0) {
      return -1;
    }
    if (c.type->len >= 0) {
      bytes += v.size();
      continue;
    }
    // A value's length, a pointer's as the value it names.
    sm2::toast_ptr_t tp;
    sm2::annex_ptr_t ap;
    uint64_t len = sm2::parse_toast_ptr(v, tp) ? tp.len
                   : sm2::parse_annex_ptr(v, ap)
                       ? ap.size
                       : sm2::varlena_payload(v).size();
    // An annexed value is its pointer in place; the rest, the varlena
    // rg_build_add keeps: the shortest header, then the value.
    if (len > col_max_value) {
      bytes += sm2::annex_ptr_len;
      total += len;
    } else {
      bytes += len + (len <= 126 ? 1 : 4);
    }
  }
  total += bytes;
  return 0;
}

namespace {

/*
 * Draw the rows of b that its stats key stores, into stats
 * (../COLSTATS_PLAN.md §3.3):
 * 1. Take a full row group's rows, by b's share of one. A share that is
 *    not whole is rounded up as often as its fraction says, so that small
 *    row groups together store their share, and no more. At least one row:
 *    a table may have small row groups alone.
 * 2. Draw their rnos by Floyd's algorithm. This draw and the rounding are
 *    from a seed of the version's own: a sample need not differ from run
 *    to run.
 * 3. Encode each as its values (rg_row_next), with no limit on the row
 *    as a tuple has (dg issue 99). An annexed value is its annex pointer.
 */
void draw_rows(const rg_build_t &b, uint64_t rg_id, uint32_t ver,
               rg_stats_t &stats) {
  const table_def_t &def = tbl_def(b.table);
  const uint64_t n = b.ids.size();
  // 1. The share.
  const uint64_t full = rg_rows(tbl_session(b.table)->cat);
  const uint64_t share = n * rg_stats_rows;
  std::mt19937_64 rng(rg_id << 8 | ver);
  uint64_t want = share / full;
  if (share % full != 0 && rng() % full < share % full) {
    want++;
  }
  want = std::min(n, std::max<uint64_t>(want, 1));
  // 2. The rnos.
  for (uint64_t r : floyd(n, want, rng)) {
    // 3. The row: each column's bytes, as its CG holds them, at most
    //    col_max_value; a dropped column's as null.
    std::string row;
    for (size_t c = 0; c < def.columns.size(); c++) {
      if (def.columns[c].dropped || b.nulls[c][r]) {
        put_be16(row, rg_row_null);
      } else {
        const std::string &v = b.vals[c][r];
        put_be16(row, static_cast<uint16_t>(v.size()));
        row.append(v);
      }
    }
    stats.rows.emplace_back(static_cast<uint32_t>(r), std::move(row));
  }
}

} // namespace

/* Write one row group; see colstore.h. */
int rg_build_flush(rg_build_t &b) {
  const size_t n = b.ids.size();
  if (n == 0) {
    return 0;
  }
  table_t *t = b.table;
  const table_def_t &def = tbl_def(t);
  sm1::session_t *s = tbl_session(t)->sm1;
  // 1. The row group's id, which its first row drew: never used
  //    again (../COLSTORE.md §4.1). Its first version is 0
  //    (../COLSTORE.md §4.5). A compaction names the next version of
  //    its row group instead.
  const uint64_t rg_id = b.rg_id;
  const uint32_t ver = b.ver;
  rg_meta_t meta;
  meta.annex_bytes = b.annex.size;
  meta.rows = static_cast<uint32_t>(n);
  meta.rows0 = b.rows0;
  meta.dropped = b.dropped;
  meta.id_min = UINT64_MAX;
  rg_stats_t stats;
  // 2. The CG of each column, _id's first, its filter key, and its
  //    sketch for the stats key.
  auto write_cg = [&](int32_t attnum, const sm2::cg_column_t &col,
                      const std::vector<sm2::cg_value_t> &v) -> int {
    sm2::cg_built_t built;
    if (sm2::cg_build(col, v, built) != 0) {
      return -1;
    }
    std::string name = rg_file_name(attnum);
    if (sm1::fileset_write(s, def.storeid, rg_id, ver, name, built.file) != 0) {
      return -1;
    }
    rg_col_t c;
    c.attnum = attnum;
    c.size = built.file.size();
    c.crc = sm0::crc32c(built.file);
    c.stats = std::move(built.stats);
    if (sm1::insert_new(s, def.storeid, filter_key(rg_id, ver, attnum),
                        built.filter) != 0) {
      return -1;
    }
    meta.cols.push_back(std::move(c));
    if (attnum >= 0) {
      stats.sketches.emplace_back(attnum, std::move(built.sketch));
    }
    return 0;
  };
  {
    std::vector<std::string> ib(n);
    std::vector<sm2::cg_value_t> v(n);
    for (size_t r = 0; r < n; r++) {
      meta.id_min = std::min(meta.id_min, b.ids[r]);
      meta.id_max = std::max(meta.id_max, b.ids[r]);
      ib[r] = id_bytes(b.ids[r]);
      v[r] = {ib[r], false};
    }
    if (write_cg(-1, {&sm2::type_int8, -1, nullptr}, v) != 0) {
      return -1;
    }
  }
  for (size_t i = 0; i < def.columns.size(); i++) {
    const column_def_t &c = def.columns[i];
    if (c.dropped) {
      continue;
    }
    std::vector<sm2::cg_value_t> v(n);
    for (size_t r = 0; r < n; r++) {
      v[r] = {b.vals[i][r], static_cast<bool>(b.nulls[i][r]), b.keys[i][r],
              b.hashes[i][r]};
    }
    if (write_cg(static_cast<int32_t>(i), {c.type, c.typmod, c.collation}, v) !=
        0) {
      return -1;
    }
  }
  // 3. The stats key.
  std::string payload;
  draw_rows(b, rg_id, ver, stats);
  rg_stats_encode(stats, payload);
  if (sm1::insert_new(s, def.storeid, rg_stats_key(rg_id, ver), payload) != 0) {
    return -1;
  }
  // 4. The RG key, once its files are durable (../COLSTORE.md §13):
  //    sm1::fileset_put syncs the annex's files first.
  if (rg_meta_encode(meta, payload) != 0 ||
      sm1::fileset_put(s, def.storeid, rg_id, ver, payload) != 0) {
    return -1;
  }
  // 5. The next row group starts empty, and new.
  b.rg_id = 0;
  b.ver = 0;
  b.rows0 = 0;
  b.dropped.clear();
  b.ids.clear();
  b.bytes = 0;
  b.annexed = 0;
  b.annex = sm2::annex_writer_t();
  for (size_t i = 0; i < b.vals.size(); i++) {
    b.vals[i].clear();
    b.nulls[i].clear();
    b.keys[i].clear();
    b.hashes[i].clear();
  }
  return 0;
}

/* Free a row group read; see colstore.h. */
void rg_read_close(rg_read_t &r) {
  for (sm2::cg_t *cg : r.cgs) {
    sm2::cg_close(cg);
  }
  sm2::cg_close(r.ids);
  r = rg_read_t();
}

namespace {

/*
 * Read the CGs of version ver of row group rg_id, with metadata meta,
 * into r: the _id CG if with_ids, and those of the columns in cols, every
 * column if cols is empty; not its rows deleted. ids, if not nullptr, is
 * its _id CG, read already, which r takes. Returns 0 or -1.
 */
int rg_read_cgs(table_t *table, uint64_t rg_id, uint32_t ver, rg_meta_t meta,
                const std::vector<uint8_t> &cols, rg_read_t &r,
                bool with_ids = true, sm2::cg_t *ids = nullptr) {
  rg_read_close(r);
  r.ids = ids;
  const table_def_t &def = tbl_def(table);
  sm1::session_t *s = tbl_session(table)->sm1;
  r.rg_id = rg_id;
  r.ver = ver;
  r.meta = std::move(meta);
  r.cgs.assign(def.columns.size(), nullptr);
  std::vector<uint8_t> in_rg(def.columns.size(), false);
  // 1. Each CG wanted: its file, checked against its RG key.
  for (const rg_col_t &c : r.meta.cols) {
    bool want = c.attnum < 0
                    ? with_ids && !r.ids
                    : static_cast<size_t>(c.attnum) < def.columns.size() &&
                          !def.columns[c.attnum].dropped &&
                          (cols.empty() ||
                           (static_cast<size_t>(c.attnum) < cols.size() &&
                            cols[c.attnum]));
    if (!want) {
      continue;
    }
    std::string file;
    if (sm1::fileset_read(s, def.storeid, rg_id, ver, rg_file_name(c.attnum), 0,
                          UINT64_MAX, file) != 0) {
      return -1;
    }
    if (file.size() != c.size || sm0::crc32c(file) != c.crc) {
      return corrupt(rg_ver_name(rg_id, ver) + "'s CG " +
                     rg_file_name(c.attnum) + " is not what its key names");
    }
    sm2::cg_t *cg = nullptr;
    const sm2::type_t *type =
        c.attnum < 0 ? &sm2::type_int8 : def.columns[c.attnum].type;
    if (sm2::cg_open(file, type, cg) != 0) {
      return -1;
    }
    if (c.attnum < 0) {
      r.ids = cg;
    } else {
      r.cgs[c.attnum] = cg;
      in_rg[c.attnum] = true;
    }
  }
  // 2. Each column wanted that has no CG here, added since the row
  //    group was written: its missing value in every row, or null
  //    (../COLSTORE.md §14).
  r.added.assign(def.columns.size(), false);
  for (size_t a = 0; a < def.columns.size(); a++) {
    const column_def_t &cd = def.columns[a];
    r.added[a] = !in_rg[a] && !cd.dropped && cd.missing.has_value() &&
                 (cols.empty() || (a < cols.size() && cols[a]));
    if (in_rg[a] || r.added[a]) {
      r.present.push_back({static_cast<uint32_t>(a), r.cgs[a], cd.type});
    }
  }
  if (with_ids && !r.ids) {
    return corrupt(rg_ver_name(rg_id, ver) + " has no _id CG");
  }
  return 0;
}

} // namespace

/* Read a row group for a scan; see colstore.h. */
int rg_read_open(table_t *table, uint64_t rg_id, uint32_t ver, rg_meta_t meta,
                 const std::vector<uint8_t> &cols, bool with_ids,
                 rg_read_t &r) {
  // 1. Its CGs.
  if (rg_read_cgs(table, rg_id, ver, std::move(meta), cols, r, with_ids) != 0) {
    return -1;
  }
  // 2. Its rows deleted, at the transaction's view, as flags by
  //    rno (../COLSTORE.md §12).
  return col_dead(table, rg_id, ver, r.meta.rows, r.deleted, r.ndeleted);
}

namespace {

/*
 * Set flags[i] to TY_VEC_NOTVALID for each bit i set of bits, a validmap's
 * bytes, and return the number set; the other flags are 0 already. A
 * validmap is mostly zeros, so 8 rows with none dead cost one test:
 * 1. Copy the byte into each of 8 lanes, and keep bit k in lane k.
 * 2. Make each lane that is not 0 a 1: no lane carries into the next.
 */
uint32_t validmap_flags(std::string_view bits, std::vector<uint8_t> &flags) {
  static_assert(1 == TY_VEC_NOTVALID);
  static_assert(std::endian::native == std::endian::little);
  uint32_t set = 0;
  const size_t n = flags.size();
  for (size_t at = 0; at < n && at / 8 < bits.size(); at += 8) {
    const uint64_t b = static_cast<unsigned char>(bits[at / 8]);
    if (0 == b) {
      continue;
    }
    // 1. and 2.
    uint64_t x = (b * 0x0101010101010101u) & 0x8040201008040201u;
    x = ((x + 0x7f7f7f7f7f7f7f7fu) >> 7) & 0x0101010101010101u;
    const size_t len = std::min<size_t>(8, n - at);
    if (len < 8) {
      x &= (uint64_t(1) << (8 * len)) - 1;
    }
    memcpy(&flags[at], &x, len);
    set += static_cast<uint32_t>(std::popcount(x));
  }
  return set;
}

} // namespace

/* The first byte of a deletes entry: its format. */
constexpr char deletes_format = 1;

/* Encode a deletes entry; see colstore.h. */
std::string deletes_encode(const std::vector<uint8_t> &bits) {
  uint32_t n = 0;
  for (uint8_t b : bits) {
    n += static_cast<uint32_t>(std::popcount(b));
  }
  std::string out(1, deletes_format);
  sm0::put_be32(out, n);
  out.append(reinterpret_cast<const char *>(bits.data()), bits.size());
  return out;
}

/* Decode a deletes entry; see colstore.h. */
int deletes_decode(std::string_view in, uint32_t &count,
                   std::string_view &bits) {
  if (in.size() < 5 || deletes_format != in[0]) {
    return corrupt("a deletes entry is not of its format");
  }
  count = sm0::get_be32(in.data() + 1);
  bits = in.substr(5);
  return 0;
}

namespace {

/*
 * Read the deletes entry of version ver of row group rg_id of table, as the
 * transaction sees it: 0 with its count and bits, which view the session's
 * last read, 1 if there is none, or -1.
 */
int read_deletes(table_t *table, uint64_t rg_id, uint32_t ver, uint32_t &count,
                 std::string_view &bits) {
  std::string_view d;
  int r = sm1::read(tbl_session(table)->sm1, tbl_def(table).storeid,
                    deletes_key(rg_id, ver), d);
  if (0 != r) {
    return r;
  }
  return deletes_decode(d, count, bits);
}

} // namespace

/* A version's rows deleted; see colstore.h. */
int col_dead(table_t *table, uint64_t rg_id, uint32_t ver, uint32_t rows,
             std::vector<uint8_t> &dead, uint32_t &ndead) {
  dead.clear();
  ndead = 0;
  std::string_view bits;
  int r = read_deletes(table, rg_id, ver, ndead, bits);
  if (0 != r) {
    return r < 0 ? -1 : 0;
  }
  dead.assign(rows, 0);
  ndead = validmap_flags(bits, dead);
  return 0;
}

/* The count of a version's rows deleted; see colstore.h. */
int col_count_dead(table_t *table, uint64_t rg_id, uint32_t ver, uint32_t &n) {
  n = 0;
  std::string_view bits;
  return read_deletes(table, rg_id, ver, n, bits) < 0 ? -1 : 0;
}

/* Whether bit rno is set in bits; see colstore.h. */
bool col_bit(const std::vector<uint8_t> &bits, uint32_t rno) {
  return rno / 8 < bits.size() && 0 != (bits[rno / 8] >> (rno % 8) & 1);
}

/*
 * Hold a version's deletes for a write; see colstore.h:
 * 1. Changed by this transaction already: what it holds.
 * 2. Else read the newest entry. X on the row group keeps it the newest.
 * 3. Above read committed, read the entry of the transaction's view too.
 *    Another is a commit since the snapshot: a write over it would show
 *    this transaction the deletes that its snapshot must not see.
 */
int col_hold_deletes(table_t *table, uint64_t rg_id, uint32_t ver,
                     rg_deletes_t *&out) {
  session_t *ss = tbl_session(table);
  // 1. Held already.
  const rg_name_t name{tbl_def(table).storeid, rg_id, ver};
  auto it = ss->deletes.find(name);
  if (ss->deletes.end() != it) {
    out = &it->second;
    return 0;
  }
  // 2. The newest entry.
  rg_deletes_t d;
  d.depth = ss->depth;
  uint32_t n;
  std::string_view bits;
  bool was = false;
  if (0 != sm1::view_latest(ss->sm1, true, &was)) {
    return -1;
  }
  int r = read_deletes(table, rg_id, ver, n, bits);
  sm1::view_latest(ss->sm1, was);
  if (r < 0) {
    return -1;
  }
  if (0 == r) {
    d.base.assign(bits.begin(), bits.end());
    d.before = n;
    d.written = true;
  }
  // 3. The one seen.
  if (sm1::xctlevel_t::read_committed != ss->level) {
    r = read_deletes(table, rg_id, ver, n, bits);
    if (r < 0) {
      return -1;
    }
    if (d.written != (0 == r) ||
        (d.written && !std::equal(d.base.begin(), d.base.end(), bits.begin(),
                                  bits.end(), [](uint8_t a, char b) {
                                    return a == static_cast<uint8_t>(b);
                                  }))) {
      return sm1::seterr(sm1::SM_ERR_CONFLICT,
                         "column store: a row of the row group was changed "
                         "since the snapshot");
    }
  }
  out = &ss->deletes.emplace(name, std::move(d)).first->second;
  return 0;
}

/* The rows of a version of a row group; see colstore.h. */
int col_rows(table_t *table, uint64_t rg_id, uint32_t ver, uint32_t &rows) {
  sm1::session_t *s = tbl_session(table)->sm1;
  bool was = false;
  if (0 != sm1::view_latest(s, true, &was)) {
    return -1;
  }
  std::string payload;
  int r = sm1::fileset_get(s, tbl_def(table).storeid, rg_id, ver, payload);
  sm1::view_latest(s, was);
  if (r < 0) {
    return -1;
  }
  if (0 == r || payload.size() < 8) {
    return corrupt(rg_ver_name(rg_id, ver) + " has no metadata");
  }
  // The rows alone: a wide table's metadata takes long to decode.
  rows = sm0::get_be32(payload.data() + 4);
  return 0;
}

/* Put a row in the transaction's deletes; see colstore.h. */
int col_put_delete(session_t *s, rg_deletes_t &d, uint32_t rno) {
  if (d.own.size() <= rno / 8) {
    d.own.resize(rno / 8 + 1, 0);
  }
  d.own[rno / 8] |= static_cast<uint8_t>(1u << (rno % 8));
  d.dirty = true;
  s->del_dirty = true;
  if (s->depth > 0) {
    s->del_undo.push_back({&d, rno, s->depth});
  }
  // With no statement, the next read sees this write.
  return s->in_stmt ? 0 : col_flush_deletes(s);
}

namespace {

/*
 * Write the entry of version name, the deletes d: what others committed,
 * and this transaction's.
 */
int write_deletes(session_t *s, const rg_name_t &name, rg_deletes_t &d) {
  const auto &[storeid, rg_id, ver] = name;
  const std::string key = deletes_key(rg_id, ver);
  std::vector<uint8_t> bits = d.base;
  bits.resize(std::max(d.base.size(), d.own.size()), 0);
  for (size_t i = 0; i < d.own.size(); i++) {
    bits[i] |= d.own[i];
  }
  const std::string value = deletes_encode(bits);
  if (!d.written) {
    return sm1::insert(s->sm1, storeid, key, value);
  }
  if (0 == sm1::update(s->sm1, storeid, key, value)) {
    return 0;
  }
  // At read committed, another's commit since this transaction began: base
  // has it, as X on the row group was taken after it. sm1 asks for a read of
  // the newest version before it lets the write through.
  if (sm1::SM_ERR_UPDATED != sm1::errnum()) {
    return -1;
  }
  std::string_view newest;
  if (0 != sm1::read_latest(s->sm1, storeid, key, newest)) {
    return -1;
  }
  return sm1::update(s->sm1, storeid, key, value);
}

} // namespace

/*
 * Write the changed deletes entries; see colstore.h:
 * 1. With a statement running, begin one inside: sm1 fails the second
 *    write of a key by one statement, and a statement can flush twice.
 * 2. Write each entry that has a bit not written.
 * 3. End the inner statement.
 */
int col_flush_deletes(session_t *s) {
  if (!s->del_dirty) {
    return 0;
  }
  // 1. A statement of sm1's alone.
  sm1::stmt_t outer;
  if (s->in_stmt && 0 != sm1::stmt_begin(s->sm1, outer)) {
    return -1;
  }
  // 2. The entries.
  int rc = 0;
  for (auto &[name, d] : s->deletes) {
    if (!d.dirty) {
      continue;
    }
    rc = write_deletes(s, name, d);
    if (0 != rc) {
      break;
    }
    d.written = true;
    d.dirty = false;
  }
  s->del_dirty = 0 != rc;
  // 3. The outer statement again; a failed write keeps its error.
  if (s->in_stmt) {
    const sm1::errnum_t e = sm1::errnum();
    const std::string msg = 0 != rc ? sm1::errmsg() : "";
    if (0 != sm1::stmt_end(s->sm1, outer) && 0 == rc) {
      return -1;
    }
    if (0 != rc) {
      return sm1::seterr(e, msg);
    }
  }
  return rc;
}

/*
 * Take back the deletes made at depth d or deeper; see colstore.h:
 * 1. Clear each bit put there.
 * 2. Drop each version first changed there: its row group's lock went.
 * 3. What is left was written before the savepoint, or is not there.
 */
void col_undo_deletes(session_t *s, int d) {
  // 1. The bits, newest first.
  while (!s->del_undo.empty() && s->del_undo.back().depth >= d) {
    const rg_delete_undo_t &u = s->del_undo.back();
    u.of->own[u.rno / 8] &= static_cast<uint8_t>(~(1u << (u.rno % 8)));
    s->del_undo.pop_back();
  }
  // 2. and 3. The versions.
  auto any = [](const std::vector<uint8_t> &v) {
    return std::any_of(v.begin(), v.end(), [](uint8_t b) { return 0 != b; });
  };
  for (auto it = s->deletes.begin(); it != s->deletes.end();) {
    if (it->second.depth >= d) {
      it = s->deletes.erase(it);
      continue;
    }
    it->second.dirty = false;
    it->second.written = any(it->second.base) || any(it->second.own);
    ++it;
  }
  s->del_dirty = false;
}

/* The bytes of the row groups' CGs; see colstore.h. */
int col_bytes(table_t *table, uint64_t &bytes, uint64_t &rows) {
  bytes = 0;
  rows = 0;
  std::vector<sm1::fileset_t> rgs;
  if (sm1::fileset_list(tbl_session(table)->sm1, tbl_def(table).storeid, rgs) !=
      0) {
    return -1;
  }
  for (const sm1::fileset_t &f : rgs) {
    rg_meta_t meta;
    if (rg_meta_decode(f.payload, meta) != 0) {
      return -1;
    }
    for (const rg_col_t &c : meta.cols) {
      bytes += c.size;
    }
    bytes += meta.annex_bytes;
    rows += meta.rows;
  }
  return 0;
}

/* The next live row of a row group; see colstore.h. */
int rg_read_next(table_t *table, rg_read_t &r, uint64_t &id,
                 std::span<sm2::datum_t> values, std::span<bool> isnull,
                 const uint8_t *keep) {
  const table_def_t &def = tbl_def(table);
  // The columns r does not hold are null in each row: set once.
  if (!r.nulled) {
    for (size_t c = 0; c < values.size(); c++) {
      values[c] = 0;
      isnull[c] = true;
    }
    r.nulled = true;
  }
  while (r.at < sm2::cg_rows(r.ids)) {
    uint32_t i = r.at++;
    std::string_view d;
    if (sm2::cg_get(r.ids, i, d) != 0 || d.size() != 8) {
      return corrupt("an _id CG's row is not an _id");
    }
    uint64_t row_id;
    memcpy(&row_id, d.data(), 8);
    // A row deleted is gone from this row group.
    if (i < r.deleted.size() && r.deleted[i]) {
      continue;
    }
    // A row the filter dropped is not read.
    if (keep && 0 == keep[i]) {
      continue;
    }
    for (const rg_present_t &p : r.present) {
      // No CG: added since, with a missing value.
      if (!p.cg) {
        d = *def.columns[p.attnum].missing;
      } else if (sm2::cg_get(p.cg, i, d) == 1) {
        values[p.attnum] = 0;
        isnull[p.attnum] = true;
        continue;
      }
      values[p.attnum] = to_datum(p.type, d);
      isnull[p.attnum] = false;
    }
    id = row_id;
    r.last = i;
    return 0;
  }
  return 1;
}

/* Put a bulk load's last rows into the delta store; see colstore.h. */
int rg_build_to_delta(
    rg_build_t &b,
    const std::function<int(uint64_t, std::span<const sm2::datum_t>,
                            std::span<const bool>)> &insert) {
  const table_def_t &def = tbl_def(b.table);
  const size_t ncols = def.columns.size();
  std::vector<sm2::datum_t> values(ncols);
  std::unique_ptr<bool[]> isnull(new bool[ncols]);
  for (size_t r = 0; r < b.ids.size(); r++) {
    for (size_t c = 0; c < ncols; c++) {
      isnull[c] = b.nulls[c][r];
      // An annexed value is read back: the delta row holds it.
      if (!isnull[c] && !b.keys[c][r].empty()) {
        std::string full;
        if (tbl_fetch(b.table, b.vals[c][r], full) != 0) {
          return -1;
        }
        b.vals[c][r] = sm2::make_varlena(full);
      }
      values[c] = isnull[c] ? 0 : to_datum(def.columns[c].type, b.vals[c][r]);
    }
    if (insert(b.ids[r], values, std::span<const bool>(isnull.get(), ncols)) !=
        0) {
      return -1;
    }
  }
  b.ids.clear();
  b.rg_id = 0;
  b.bytes = 0;
  b.annexed = 0;
  b.annex = sm2::annex_writer_t();
  for (size_t c = 0; c < ncols; c++) {
    b.vals[c].clear();
    b.nulls[c].clear();
    b.keys[c].clear();
    b.hashes[c].clear();
  }
  return 0;
}

/* Open the row group part of a scan; see colstore.h. */
int col_scan_open(table_t *table, std::vector<uint8_t> cols,
                  std::vector<col_bound_t> bounds, uint64_t id_lo,
                  uint64_t id_hi, col_scan_t *&out) {
  out = nullptr;
  std::unique_ptr<col_scan_t> c(new col_scan_t);
  c->table = table;
  c->cols = std::move(cols);
  c->bounds = std::move(bounds);
  c->id_lo = id_lo;
  c->id_hi = id_hi;
  const table_def_t &def = tbl_def(table);
  // The zonemaps it reads: of the columns read, or all, and the bounds'.
  c->zonemaps = c->cols;
  c->zonemaps.resize(def.columns.size(), c->cols.empty());
  for (const col_bound_t &b : c->bounds) {
    if (b.attnum >= 0 && static_cast<size_t>(b.attnum) < def.columns.size()) {
      c->zonemaps[b.attnum] = 1;
    }
  }
  c->values.assign(def.columns.size(), 0);
  c->isnull.reset(new bool[def.columns.size()]);
  // The row groups the transaction sees: advance_rgs reads their RG keys.
  if (sm1::fileset_open(tbl_session(table)->sm1, def.storeid, c->list) != 0) {
    return -1;
  }
  out = c.release();
  return 0;
}

namespace {

/*
 * Whether version ver of row group rg_id, with metadata meta, may
 * hold a row of scan c (../COLSTORE.md §6.2). 1, 0, or -1.
 * 1. Its _id range.
 * 2. Each bound against its CG's zonemap, in memory.
 * 3. Each equality or IN against its CG's filter, read from sm1: only
 *    for a row group that no zonemap skips.
 */
int may_hold(col_scan_t *c, uint64_t rg_id, uint32_t ver,
             const rg_meta_t &meta) {
  // 1. The _id range.
  if (meta.id_max < c->id_lo || meta.id_min > c->id_hi) {
    return 0;
  }
  const table_def_t &def = tbl_def(c->table);
  sm1::session_t *s = tbl_session(c->table)->sm1;
  for (const bool filters : {false, true}) {
    for (const col_bound_t &b : c->bounds) {
      const rg_col_t *col = nullptr;
      for (const rg_col_t &x : meta.cols) {
        if (x.attnum == b.attnum) {
          col = &x;
        }
      }
      // A column added since the row group was sealed is its missing
      // value in every row: not pruned here.
      if (!col || b.attnum < 0 ||
          static_cast<size_t>(b.attnum) >= def.columns.size()) {
        continue;
      }
      const column_def_t &cd = def.columns[b.attnum];
      sm2::cg_column_t cc{cd.type, cd.typmod, cd.collation};
      const sm2::cg_bound_t &bb = b.bound;
      // 2. The zonemap.
      if (!filters) {
        if (!sm2::cg_may_match(cc, col->stats, {}, bb)) {
          return 0;
        }
        continue;
      }
      // 3. The filter, read only for a test it can answer, as
      //    cg_may_match tests it.
      const bool eq = bb.has_in || (bb.has_lo && bb.has_hi && bb.lo_incl &&
                                    bb.hi_incl && bb.lo == bb.hi);
      if (!eq) {
        continue;
      }
      std::string_view d;
      int r = sm1::read(s, def.storeid, filter_key(rg_id, ver, b.attnum), d);
      if (r < 0) {
        return -1;
      }
      if (r == 0 && !sm2::cg_may_match(cc, col->stats,
                                       std::string(d.data(), d.size()), bb)) {
        return 0;
      }
    }
  }
  return 1;
}

/*
 * The RG keys a scan reads at a time: up to 64, and no more once they hold
 * 256 kB. A scan of a wide table of many row groups does not hold them all,
 * and one that stops early does not read them all (ISSUE.md 2.26).
 */
constexpr size_t list_batch_rgs = 64;
constexpr size_t list_batch_bytes = size_t{256} << 10;

/* Open the next row group of c that may hold a row: col_scan_advance at
 * the snapshot it reads at. */
int advance_rgs(col_scan_t *c, bool with_ids) {
  for (;;) {
    if (c->next >= c->rgs.size()) {
      // The next batch of the list.
      c->next = 0;
      if (sm1::fileset_next(tbl_session(c->table)->sm1, c->list, list_batch_rgs,
                            list_batch_bytes, c->rgs) != 0) {
        return -1;
      }
      if (c->rgs.empty()) {
        return 1;
      }
    }
    const sm1::fileset_t &f = c->rgs[c->next++];
    rg_meta_t meta;
    if (rg_meta_decode(f.payload, meta, &c->zonemaps) != 0) {
      return -1;
    }
    int m = may_hold(c, f.rg_id, f.ver, meta);
    if (m < 0) {
      return -1;
    }
    if (m == 0) {
      continue;
    }
    if (rg_read_open(c->table, f.rg_id, f.ver, std::move(meta), c->cols,
                     with_ids, c->rg) != 0) {
      return -1;
    }
    c->open = true;
    // A row group a fifth dead is queued for its compaction: the job its
    // commit queued gave up, or a restart lost it (../COLSTORE.md §11.5).
    if (static_cast<uint64_t>(c->rg.ndeleted) * 5 >= c->rg.meta.rows) {
      sealer_enqueue_rg(tbl_session(c->table)->cat, tbl_def(c->table).oid,
                        f.rg_id, f.ver);
    }
    return 0;
  }
}

} // namespace

/*
 * Open the next row group that may hold a row; see colstore.h. Its
 * filter keys and deletes entry are read at the snapshot of the row
 * group list, which the scan kept if its opens ran in a statement of
 * their own: at the newest state, a row updated since would be dead in
 * its row group and missing from the delta store (ISSUE.md 1.25).
 */
int col_scan_advance(col_scan_t *c, bool with_ids) {
  if (!c->snapshot) {
    return advance_rgs(c, with_ids);
  }
  return at_snapshot(tbl_session(c->table), *c->snapshot,
                     [&] { return advance_rgs(c, with_ids); });
}

/* The next row of the row groups, as datums; see colstore.h. */
int col_scan_row(col_scan_t *c, uint64_t &id) {
  const size_t ncols = tbl_def(c->table).columns.size();
  for (;;) {
    if (!c->open) {
      // The next row group that may hold a row.
      int a = col_scan_advance(c);
      if (a != 0) {
        return a;
      }
      if (c->filter) {
        // The row group's rows, tested whole by the filter.
        const int m = col_scan_filter_rg(c);
        if (m < 0) {
          return -1;
        }
        if (m > 0) {
          rg_read_close(c->rg);
          c->open = false;
          continue;
        }
      }
    }
    int r = rg_read_next(c->table, c->rg, id, c->values,
                         std::span<bool>(c->isnull.get(), ncols), c->match);
    if (r < 0) {
      return -1;
    }
    if (r == 1) {
      rg_read_close(c->rg);
      c->open = false;
      continue;
    }
    if (id < c->id_lo || id > c->id_hi) {
      continue;
    }
    return 0;
  }
}

/* The next row of the row groups, as a tuple; see colstore.h. */
int col_scan_next(col_scan_t *c, uint64_t &id, std::string_view &tuple) {
  const table_def_t &def = tbl_def(c->table);
  int r = col_scan_row(c, id);
  if (r != 0) {
    return r;
  }
  if (sm2::tup_encode(
          def.desc, c->values,
          std::span<const bool>(c->isnull.get(), def.columns.size()),
          c->tuple) != 0) {
    return -1;
  }
  tuple = c->tuple;
  return 0;
}

namespace {

/*
 * Whether row rno of version ver of row group rg_id is deleted, as
 * the transaction sees it: 1, 0, or -1.
 */
int rno_dead(table_t *table, uint64_t rg_id, uint32_t ver, uint32_t rno) {
  uint32_t n;
  std::string_view bits;
  int r = read_deletes(table, rg_id, ver, n, bits);
  if (r < 0) {
    return -1;
  }
  return 0 == r && validmap_test(bits, rno) ? 1 : 0;
}

} // namespace

/* Whether a place is still that of a live row; see colstore.h. */
int col_live_at(table_t *table, place_t place) {
  uint32_t ver = place.ver;
  rg_meta_t meta;
  int r = col_newest_version(table, place.rg_id, ver, meta);
  if (r != 0) {
    return r < 0 ? -1 : 0;
  }
  if (ver != place.ver) {
    return 0;
  }
  sm1::session_t *s = tbl_session(table)->sm1;
  bool was = false;
  if (sm1::view_latest(s, true, &was) != 0) {
    return -1;
  }
  r = rno_dead(table, place.rg_id, place.ver, place.rno);
  sm1::view_latest(s, was);
  return r < 0 ? -1 : 1 - r;
}

namespace {

/*
 * The rno of row id in an _id CG, into rno: a binary search if its
 * _ids ascend, else a walk. 0, 1 if it holds none, or -1.
 */
int id_rno(const sm2::cg_t *ids, bool sorted, uint64_t id, uint32_t &rno) {
  // An _id as int8 orders: its key's order, which sorted is of.
  auto at = [ids](uint32_t i, int64_t &v) -> int {
    std::string_view d;
    if (sm2::cg_get(ids, i, d) != 0 || d.size() != 8) {
      return corrupt("an _id CG's row is not an _id");
    }
    memcpy(&v, d.data(), 8);
    return 0;
  };
  const int64_t want = static_cast<int64_t>(id);
  const uint32_t n = sm2::cg_rows(ids);
  int64_t v = 0;
  if (!sorted) {
    for (uint32_t i = 0; i < n; i++) {
      if (at(i, v) != 0) {
        return -1;
      }
      if (want == v) {
        rno = i;
        return 0;
      }
    }
    return 1;
  }
  // The first row whose _id is not below id.
  uint32_t lo = 0, hi = n;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (at(mid, v) != 0) {
      return -1;
    }
    if (v < want) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo == n) {
    return 1;
  }
  if (at(lo, v) != 0) {
    return -1;
  }
  if (want != v) {
    return 1;
  }
  rno = lo;
  return 0;
}

/* The place of row id's live copy: newest committed with latest. */
int find_row(table_t *table, uint64_t id, bool latest, place_t &place) {
  sm1::session_t *s = tbl_session(table)->sm1;
  // Read the newest committed state, then the view as it was.
  bool was = false;
  if (latest && sm1::view_latest(s, true, &was) != 0) {
    return -1;
  }
  int rc = col_lookup(table, id, place, nullptr);
  if (latest) {
    sm1::view_latest(s, was);
  }
  return rc;
}

} // namespace

/* Copy a row's datums; see colstore.h. */
int row_copy(const table_def_t &def, const sm2::datum_t *values,
             const bool *isnull, row_copy_t &out) {
  const size_t ncols = def.columns.size();
  if (out.values.size() != ncols || !out.isnull) {
    out.values.resize(ncols);
    out.isnull.reset(new bool[ncols]);
  }
  out.bytes.clear();
  // 1. Each value: a by-reference one as its offset in bytes, which may
  //    still move.
  for (size_t i = 0; i < ncols; i++) {
    out.isnull[i] = isnull[i];
    out.values[i] = isnull[i] ? 0 : values[i];
    const column_def_t &c = def.columns[i];
    if (isnull[i] || c.type->byval) {
      continue;
    }
    std::string_view v;
    if (sm2::datum_bytes(c.type, c.typmod, values[i], v) != 0) {
      return -1;
    }
    out.values[i] = out.bytes.size();
    out.bytes.append(v);
  }
  // 2. bytes stays where it is now: the offsets become pointers.
  for (size_t i = 0; i < ncols; i++) {
    if (!isnull[i] && !def.columns[i].type->byval) {
      out.values[i] = sm2::datum_from_ptr(out.bytes.data() + out.values[i]);
    }
  }
  return 0;
}

/* Look up row id in the row groups; see colstore.h. */
int col_lookup(table_t *table, uint64_t id, place_t &place, row_copy_t *row) {
  place = place_t();
  const table_def_t &def = tbl_def(table);
  sm1::session_t *s = tbl_session(table)->sm1;
  // _id = id, in key bytes, for the _id CG's filter.
  const sm2::cg_column_t idcol{&sm2::type_int8, -1, nullptr};
  sm2::cg_bound_t eq;
  eq.not_null = true;
  eq.has_in = true;
  eq.in.emplace_back();
  if (sm2::type_int8.key_encode(id_bytes(id), -1, nullptr, eq.in[0]) != 0) {
    return -1;
  }
  // 1. The row groups the transaction sees: their RG keys alone.
  std::vector<sm1::fileset_t> rgs;
  if (sm1::fileset_list(s, def.storeid, rgs) != 0) {
    return -1;
  }
  rg_read_t r;
  defer { rg_read_close(r); };
  for (const sm1::fileset_t &f : rgs) {
    rg_meta_t meta;
    if (rg_meta_decode(f.payload, meta) != 0) {
      return -1;
    }
    // 2. Its _id range.
    if (id < meta.id_min || id > meta.id_max) {
      continue;
    }
    // 3. Its _id CG's filter.
    const rg_col_t *idc = nullptr;
    for (const rg_col_t &c : meta.cols) {
      if (c.attnum < 0) {
        idc = &c;
      }
    }
    if (!idc) {
      return corrupt(rg_ver_name(f.rg_id, f.ver) + " has no _id CG");
    }
    const bool sorted = idc->stats.sorted;
    std::string_view filter;
    int got = sm1::read(s, def.storeid, filter_key(f.rg_id, f.ver, -1), filter);
    if (got < 0) {
      return -1;
    }
    if (!sm2::cg_may_match(idcol, idc->stats,
                           0 == got ? filter : std::string_view(), eq)) {
      continue;
    }
    // 4. Its _id CG alone, and the row's rno in it.
    if (rg_read_cgs(table, f.rg_id, f.ver, meta, {false}, r) != 0) {
      return -1;
    }
    uint32_t rno = 0;
    int found = id_rno(r.ids, sorted, id, rno);
    if (found != 0) {
      if (found < 0) {
        return -1;
      }
      continue;
    }
    // 5. A dead copy: the live one, if any, is in another row group.
    int dead = rno_dead(table, f.rg_id, f.ver, rno);
    if (dead != 0) {
      if (dead < 0) {
        return -1;
      }
      continue;
    }
    place = {f.rg_id, f.ver, rno};
    if (!row) {
      return 0;
    }
    // 6. The row, from every CG of the version: its _id CG kept.
    sm2::cg_t *ids = r.ids;
    r.ids = nullptr;
    if (rg_read_cgs(table, f.rg_id, f.ver, std::move(meta), {}, r, true, ids) !=
        0) {
      return -1;
    }
    const size_t ncols = def.columns.size();
    std::vector<sm2::datum_t> values(ncols);
    std::unique_ptr<bool[]> isnull(new bool[ncols]);
    r.at = rno;
    uint64_t row_id = 0;
    int rc = rg_read_next(table, r, row_id, values,
                          std::span<bool>(isnull.get(), ncols));
    if (rc != 0) {
      return rc < 0 ? -1 : corrupt(rg_ver_name(f.rg_id, f.ver) + " lost a row");
    }
    return row_copy(def, values.data(), isnull.get(), *row);
  }
  return 1;
}

/* The place of row id's live copy, newest committed; see colstore.h. */
int col_find_latest(table_t *table, uint64_t id, place_t &place) {
  return find_row(table, id, true, place);
}

/* The place of row id's live copy, as seen; see colstore.h. */
int col_find_seen(table_t *table, uint64_t id, place_t &place) {
  return find_row(table, id, false, place);
}

/* The newest version of a row group; see colstore.h. */
int col_newest_version(table_t *table, uint64_t rg_id, uint32_t &ver,
                       rg_meta_t &meta) {
  const table_def_t &def = tbl_def(table);
  sm1::session_t *s = tbl_session(table)->sm1;
  bool was = false;
  if (sm1::view_latest(s, true, &was) != 0) {
    return -1;
  }
  defer { sm1::view_latest(s, was); };
  // 1. The version named on entry, by its _id CG's filter key, which
  //    lives as long as its RG key: one read. Its metadata is the
  //    caller's already: a list of every row group for each row
  //    written would cost the table's row groups (ISSUE.md 2.8).
  {
    std::string_view d;
    int r = sm1::read(s, def.storeid, filter_key(rg_id, ver, -1), d);
    if (r < 0) {
      return -1;
    }
    if (r == 0) {
      return 0;
    }
  }
  // 2. Else each version, for the row group's. In ascending order: a
  //    compaction that commits between two reads puts a later version.
  std::string payload;
  for (uint32_t v = 0; v <= sm1::fileset_last_ver; v++) {
    int r = sm1::fileset_get(s, def.storeid, rg_id, v, payload);
    if (r < 0) {
      return -1;
    }
    if (r == 1) {
      ver = v;
      return rg_meta_decode(payload, meta);
    }
  }
  return 1;
}

/* A version's metadata as the transaction sees it; see colstore.h. */
int col_meta_seen(table_t *table, uint64_t rg_id, uint32_t ver,
                  rg_meta_t &meta) {
  if (col_meta_hook) {
    col_meta_hook();
  }
  std::string payload;
  int r = sm1::fileset_get(tbl_session(table)->sm1, tbl_def(table).storeid,
                           rg_id, ver, payload);
  if (r <= 0) {
    return r < 0 ? -1 : 1;
  }
  return rg_meta_decode(payload, meta);
}

namespace {

/*
 * A row group job on one version, compaction's or elimination's, in
 * the caller's transaction at the newest committed state: a statement
 * of its own, so it sees the transaction's deletes; a savepoint, so a
 * give-up leaves nothing; and X on the row group.
 */
struct rg_job_t {
  explicit rg_job_t(table_t *t) : table(t), s(tbl_session(t)->sm1) {}

  table_t *table;
  sm1::session_t *s;
  stmt_t outer; /* the caller's statement, if it runs one */
  int depth = -1;
  bool was = false;
  rg_meta_t meta;

  /*
   * Give up with rc: the view and the statement as they were, nothing
   * left written, and no savepoint. If rc is -1, the job's error stays
   * the error.
   */
  int give_up(int rc) {
    const sm1::errnum_t e = sm1::errnum();
    const std::string msg = rc < 0 ? sm1::errmsg() : "";
    session_t *ss = tbl_session(table);
    sm1::view_latest(s, was);
    bool ok = depth < 0 ||
              (sm3::rollback(ss, depth) == 0 && sm3::forget(ss, depth) == 0);
    ok = sm3::stmt_end(ss, outer) == 0 && ok;
    if (rc < 0) {
      return sm1::seterr(e, msg);
    }
    return ok ? rc : -1;
  }

  /*
   * Begin on version ver of row group rg_id:
   * 1. Begin a statement, read the newest committed state, and set a
   *    savepoint.
   * 2. Take X on the row group, if no writer holds IX.
   * 3. Read the version's RG key: gone is SM_ERR_NOTFOUND.
   * Returns 0 to go on; 1, given up; or -1, given up.
   */
  int begin(uint64_t rg_id, uint32_t ver) {
    const table_def_t &def = tbl_def(table);
    session_t *ss = tbl_session(table);
    // 1. A statement; the newest committed state; a savepoint.
    if (sm3::stmt_begin(ss, outer) != 0) {
      return -1;
    }
    if (sm1::view_latest(s, true, &was) != 0 ||
        (depth = sm3::savepoint(ss)) < 0) {
      return give_up(-1);
    }
    // 2. X on the row group, NOWAIT: the sealer waits for no writer.
    int got = sm1::trylock_row(s, def.storeid, rg_lock_key(rg_id),
                               sm1::SM_LOCKMODE_EX, false, rglock_relid);
    if (got != 0) {
      return got < 0 ? give_up(-1) : give_up(0) == 0 ? 1 : -1;
    }
    // 3. The version.
    int f = col_meta_seen(table, rg_id, ver, meta);
    if (f != 0) {
      return give_up(
          f < 0 ? -1
                : sm1::seterr(sm1::SM_ERR_NOTFOUND,
                              "column store: no " + rg_ver_name(rg_id, ver)));
    }
    return 0;
  }

  /*
   * End on version ver of row group rg_id: erase its RG key, its stats
   * key and its filter keys; its deletes entry stays for the
   * snapshots that see it. The savepoint and the statement go. Returns
   * 0 or -1.
   */
  int end(uint64_t rg_id, uint32_t ver) {
    const table_def_t &def = tbl_def(table);
    if (sm1::fileset_erase(s, def.storeid, rg_id, ver) != 0 ||
        sm1::erase(s, def.storeid, rg_stats_key(rg_id, ver)) != 0) {
      return give_up(-1);
    }
    for (const rg_col_t &c : meta.cols) {
      if (sm1::erase(s, def.storeid, filter_key(rg_id, ver, c.attnum)) != 0) {
        return give_up(-1);
      }
    }
    sm1::view_latest(s, was);
    session_t *ss = tbl_session(table);
    return sm3::forget(ss, depth) != 0 ? -1 : sm3::stmt_end(ss, outer);
  }
};

} // namespace

/*
 * Compact a version into its next; see colstore.h:
 * 1. Begin the job: X on the row group.
 * 2. Read the version's live rows. A row lock is on the row's _id,
 *    which the next version keeps, so a holder of one stays.
 * 3. The next version's dropped set: this one's, and its dead rows.
 * 4. Write the next version with the live rows alone, in their order.
 * 5. End the job: this version's RG key, stats key and filter keys
 *    erased.
 */
int col_compact(table_t *table, uint64_t rg_id, uint32_t ver, bool &done) {
  done = false;
  if (ver >= rg_last_version) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "column store: " + rg_ver_name(rg_id, ver) +
                           " is a row group's last version");
  }
  // 1. X on the row group.
  rg_job_t j(table);
  int rc = j.begin(rg_id, ver);
  if (rc != 0) {
    return rc < 0 ? -1 : 0;
  }
  const rg_meta_t &meta = j.meta;
  // 2. The live rows.
  rg_read_t r;
  defer { rg_read_close(r); };
  if (rg_read_open(table, rg_id, ver, meta, {}, true, r) != 0) {
    return j.give_up(-1);
  }
  // The next version is named at the start: its annex pointers name it.
  rg_build_t b;
  rg_build_begin(b, table);
  b.rg_id = rg_id;
  b.ver = ver + 1;
  const size_t ncols = tbl_def(table).columns.size();
  std::vector<sm2::datum_t> values(ncols);
  std::unique_ptr<bool[]> isnull(new bool[ncols]);
  uint64_t id;
  while ((rc = rg_read_next(table, r, id, values,
                            std::span<bool>(isnull.get(), ncols))) == 0) {
    if (rg_build_add(b, id, values,
                     std::span<const bool>(isnull.get(), ncols)) != 0) {
      return j.give_up(-1);
    }
  }
  if (rc < 0) {
    return j.give_up(-1);
  }
  // 3. The dropped set, of version 0's rows.
  const uint32_t rows0 = meta.rows0 != 0 ? meta.rows0 : meta.rows;
  std::string dropped = meta.dropped;
  dropped.resize((rows0 + 7) / 8, '\0');
  for (uint32_t i = 0, k = 0; i < rows0; i++) {
    if (meta.rows0 != 0 && validmap_test(meta.dropped, i)) {
      continue;
    }
    if (k < r.deleted.size() && r.deleted[k]) {
      dropped[i / 8] = static_cast<char>(
          static_cast<unsigned char>(dropped[i / 8]) | (1u << (i % 8)));
    }
    k++;
  }
  // 4. The next version; none if no row is left.
  b.rows0 = rows0;
  b.dropped = std::move(dropped);
  if (rg_build_flush(b) != 0) {
    return j.give_up(-1);
  }
  // 5. This version's keys.
  if (j.end(rg_id, ver) != 0) {
    return -1;
  }
  done = true;
  return 0;
}

/*
 * Eliminate a row group's newest version; see colstore.h:
 * 1. Begin the job: X on the row group.
 * 2. Read the version's live rows; try each row's lock, as the write
 *    of its delta key would wait for it: a holder makes it give up.
 * 3. Give each to movein, a moved-in version in the delta store.
 * 4. End the job: the version's RG key, stats key and filter keys
 *    erased.
 */
int col_eliminate(table_t *table, uint64_t rg_id, uint32_t ver,
                  const movein_fn &movein, bool &done) {
  done = false;
  // 1. X on the row group.
  rg_job_t j(table);
  int rc = j.begin(rg_id, ver);
  if (rc != 0) {
    return rc < 0 ? -1 : 0;
  }
  // 2. The live rows, each one's lock tried; 3. each moved in.
  rg_read_t r;
  defer { rg_read_close(r); };
  if (rg_read_open(table, rg_id, ver, j.meta, {}, true, r) != 0) {
    return j.give_up(-1);
  }
  const size_t ncols = tbl_def(table).columns.size();
  std::vector<sm2::datum_t> values(ncols);
  std::unique_ptr<bool[]> isnull(new bool[ncols]);
  uint64_t id;
  while ((rc = rg_read_next(table, r, id, values,
                            std::span<bool>(isnull.get(), ncols))) == 0) {
    int lk = tbl_trylock(table, id, sm1::SM_LOCKMODE_EX);
    if (lk != 0) {
      return j.give_up(lk < 0 ? -1 : 0);
    }
    if (movein(id, values, std::span<const bool>(isnull.get(), ncols)) != 0) {
      return j.give_up(-1);
    }
  }
  if (rc < 0) {
    return j.give_up(-1);
  }
  // 4. The version's keys.
  if (j.end(rg_id, ver) != 0) {
    return -1;
  }
  done = true;
  return 0;
}

/*
 * The old versions with a deletes entry left; see colstore.h:
 * 1. Read the newest committed state.
 * 2. Scan the keys of the deletes entries, for their versions.
 * 3. Take away each version that has an RG key.
 */
int col_orphans(table_t *table, std::set<rg_ver_t> &vers) {
  vers.clear();
  const table_def_t &def = tbl_def(table);
  sm1::session_t *s = tbl_session(table)->sm1;
  // 1. The newest committed state.
  bool was = false;
  if (sm1::view_latest(s, true, &was) != 0) {
    return -1;
  }
  defer { sm1::view_latest(s, was); };
  // 2. The versions of the entries: be16(relid) || be64(rg_id) || ver.
  std::string lo, hi;
  put_be16(lo, deletes_relid);
  put_be16(hi, deletes_relid + 1);
  sm1::scan_t *c = nullptr;
  if (sm1::scan(s, def.storeid, lo.data(), lo.size(), 1, hi.data(), hi.size(),
                0, c) != 0) {
    return -1;
  }
  std::string_view k, d;
  int rc;
  while ((rc = sm1::scannxt(c, k, d)) == 0) {
    if (k.size() == 11) {
      vers.emplace(sm0::get_be64(k.data() + 2), static_cast<uint8_t>(k[10]));
    }
  }
  sm1::scanend(c);
  if (rc < 0) {
    return -1;
  }
  // 3. Less the live versions.
  std::vector<sm1::fileset_t> sets;
  if (sm1::fileset_list(s, def.storeid, sets) != 0) {
    return -1;
  }
  for (const sm1::fileset_t &f : sets) {
    vers.erase({f.rg_id, f.ver});
  }
  return 0;
}

/* Erase an old version's deletes entry; see colstore.h. */
int col_cleanup(table_t *table, uint64_t rg_id, uint32_t ver, bool &done) {
  done = false;
  const table_def_t &def = tbl_def(table);
  sm1::session_t *s = tbl_session(table)->sm1;
  // 1. Settled gone: no snapshot sees the version, so no reader reads its
  //    entry and no writer adds a row to it.
  sm1::rawpin_t *pin = sm1::rawpin_new();
  defer { sm1::rawpin_free(pin); };
  std::string_view d;
  int r = sm1::read_settled_versioned(s, def.storeid,
                                      filter_key(rg_id, ver, -1), pin, d);
  if (r != 1) {
    return r < 0 ? -1 : 0;
  }
  // 2. Its entry, at the newest committed state.
  bool was = false;
  if (sm1::view_latest(s, true, &was) != 0) {
    return -1;
  }
  defer { sm1::view_latest(s, was); };
  const std::string key = deletes_key(rg_id, ver);
  r = sm1::read(s, def.storeid, key, d);
  if (r < 0 || (r == 0 && sm1::erase(s, def.storeid, key) != 0)) {
    return -1;
  }
  done = true;
  return 0;
}

/* Close the row group part of a scan; see colstore.h. */
void col_scan_close(col_scan_t *c) {
  if (!c) {
    return;
  }
  rg_read_close(c->rg);
  delete c;
}

} // namespace sm3
