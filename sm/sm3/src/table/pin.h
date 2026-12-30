/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * pin.h -- the session's pool of pins (../ROWSTORE.md §6.4): what a
 * pin and a cursor hold, and the calls table.cc takes, holds and
 * releases them with.
 */
#ifndef SM3_TABLE_PIN_H
#define SM3_TABLE_PIN_H

#include "../catalog/internal.h"
#include "../colstore/colstore.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/*
 * A pin: one row's bytes kept in memory, and how far they are
 * deformed; or, for a row of a row group a cursor reads, the row's
 * datums, its tuple made only if asked (../COLSTORE.md §12.3). It is
 * on one of its session's lists: free, held by a read or a write, or
 * a cursor's.
 */
struct sm3::pin_t {
  sm1::rawpin_t *raw = nullptr; /* a read's row; made with the pin */
  std::string_view row;         /* the row's bytes; empty when free */
  std::string own;              /* the tuple of a row of datums, once asked */
  row_copy_t held;              /* a held pin's row of datums */
  /*
   * A row group's row as datums and null flags, one each a column of
   * def, which the cursor holds until its next row, or held does;
   * nullptr for a row of bytes. Its tuple is made into own, and row,
   * when asked.
   */
  const sm2::datum_t *datums = nullptr;
  const bool *nulls = nullptr;
  size_t deformed = 0; /* how far datums is deformed, as reader.next is */
  std::shared_ptr<const table_def_t> def; /* the row's layout */
  sm2::tup_reader_t reader;     /* how far it is deformed; begun lazily */
  uint64_t gen = 1;             /* increased on each release */
  session_t *session = nullptr; /* whose pool it is in */
  scan_t *scan = nullptr;       /* the cursor whose row it holds, or none */
  pin_t *prev = nullptr;        /* on its list */
  pin_t *next = nullptr;
};

/*
 * A cursor over a table's rows: its rel scan, and the pin of its row;
 * or, over a tree (../BTREEINDEX.md §5), the tree's entries, each row read
 * into the pin and kept if it still has its entry's key.
 */
struct sm3::scan_t {
  sm2::rel_scan_t *rel = nullptr;
  pin_t *pin = nullptr;
  sm2::index_scan_t *entries = nullptr;
  table_t *table = nullptr;
  size_t index = 0;             /* the tree's place in the table's indexes */
  session_t *session = nullptr; /* whose pool its batch's raw pins are */
  /*
   * A tree's entries read ahead, their rows read in one call
   * (../ROWSTORE.md): each entry's key, its row's key and _id,
   * and the row in a raw pin of the batch's; batch the next read's
   * size, doubling to tree_batch_max, as digres's read-ahead does.
   * The keys view the cursor's copy of one leaf (idx_scan_held), so a
   * batch ends where that leaf's entries do; good until the next batch.
   */
  std::vector<std::string_view> keys, rows;
  std::vector<uint64_t> ids;
  std::vector<sm1::rawpin_t *> raws;
  std::vector<std::string_view> tuples;
  std::vector<int> rcs;
  /* A batch's read of its rows: which entries, and the call's arrays. */
  std::vector<size_t> want_rows;
  std::vector<std::string_view> read_keys, read_tuples;
  std::vector<sm1::rawpin_t *> read_raws;
  std::vector<int> read_rcs;
  /*
   * Each entry's cut flag, and whether its row goes unread: an
   * index-only scan's (entries_only) entry, on a leaf all visible,
   * whose key gives its columns back (../BTREEINDEX.md §8).
   */
  std::vector<uint8_t> cuts, unread;
  /*
   * The iterator its batches' rows are read by, made at the first
   * batch of two or more and kept to the cursor's end, not made again
   * for each (../ROWSTORE.md §7.2).
   */
  sm1::batch_iter_t *iter = nullptr;
  size_t at = 0, n = 0, batch = 1;
  size_t last = 0; /* the entry handed out last, of the batch */
  std::string key; /* the recheck's entry key, its buffer reused */
  bool entries_done = false;
  bool entries_only = false;
  /* Whether the tree's keys give their columns back, read each batch. */
  bool key_decodable = false;
  bool reread = false; /* rollback or released pins invalidated the batch */
  bool closed = false; /* its transaction ended; never reopened */
  /* tbl_scan_cols's by-reference datums. */
  std::vector<std::optional<std::string>> datums;
  /*
   * A column store table's row groups, read before its delta store's
   * rows (../COLSTORE.md §12); nullptr once they are done, and for
   * any other table.
   */
  col_scan_t *col = nullptr;
  /*
   * The filter of that scan (tbl_scan_filtered): it tests the delta
   * rows too, after the row groups; the scan owns it.
   */
  col_filter_t *filter = nullptr;
  /* A column store table's delta rows read, for its seal's queue. */
  uint64_t delta_rows = 0;
  /* Their tuples' bytes: a value in TOAST counts as its pointer. */
  uint64_t delta_bytes = 0;
  /* That table's oid, for its seal's queue; 0 for any other table. */
  uint64_t col_oid = 0;
  /*
   * Whether the last row is a row group's, and its _id: the delta
   * cursor has the key of its own rows, a row group none.
   */
  bool col_row = false;
  uint64_t col_id = 0;
  /* That row's key, made by tbl_scan_key at its first call for it. */
  mutable std::string col_key;
  /*
   * raws[0] is the cursor's pin's own; the batch's others go back to
   * the session's pool, emptied, so their iterators and blocks go now.
   */
  ~scan_t() {
    for (size_t i = 1; i < raws.size(); i++) {
      if (raws[i]) {
        sm1::unpin(raws[i]);
        session->raws_free.push_back(raws[i]);
      }
    }
    sm1::batch_iter_free(iter);
  }
};

namespace sm3 {

/*
 * A pin from s's pool, to read a row into: a free one, or a new one
 * with its raw pin. On no list until pin_hold, pin_put or
 * pin_scan_hold.
 */
pin_t *pin_take(session_t *s);

/*
 * The pin ref holds a read's row in, taken back to read another
 * row into: off its list, refs to it stale, its row let go, but
 * its raw pin's iterator kept for sm1 to seek again (sm1's
 * ../ROWSTORE.md §5.2). nullptr if ref names no held pin; ref is
 * left naming none.
 */
pin_t *pin_reread(pin_ref_t &ref);

/* Hold row, read under def, in a taken pin, and point ref at it. */
void pin_hold(pin_t *pin, const std::shared_ptr<const table_def_t> &def,
              std::string_view row, pin_ref_t &ref);

/*
 * Hold the row of datums in a taken pin's held, a row of def, and point
 * ref at it.
 */
void pin_hold_copy(pin_t *pin, const std::shared_ptr<const table_def_t> &def,
                   pin_ref_t &ref);

/* Give a taken pin that holds no row the caller keeps back to the pool. */
void pin_put(pin_t *pin);

/* Make a taken pin scan's, for rows read under def. */
void pin_scan_hold(pin_t *pin, scan_t *scan,
                   const std::shared_ptr<const table_def_t> &def);

/* Point a cursor's pin at row, its next row, or none: refs go stale. */
void pin_scan_move(pin_t *pin, std::string_view row);

/*
 * Point a cursor's pin at its next row as datums and nulls, one each a
 * column of the pin's def, which the cursor keeps until its next row:
 * refs go stale.
 */
void pin_scan_datums(pin_t *pin, const sm2::datum_t *datums, const bool *nulls);

/* Release a held or a cursor's pin to the pool: refs go stale. */
void pin_release(pin_t *pin);

/* Make the pins of the cursors a rollback closed stale (sm1::rollback). */
void pins_rolled_back(session_t *s);

/* Close tree cursors and release their batches at transaction end. */
void close_tree_scans(session_t *s);

/* Free every pin of s's pool, at session_close. */
void pins_close(session_t *s);

} // namespace sm3

#endif /* SM3_TABLE_PIN_H */
