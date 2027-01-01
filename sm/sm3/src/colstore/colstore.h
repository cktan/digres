/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * colstore.h -- a column store table's row groups (../../COLSTORE.md):
 * their metadata, built from rows by a bulk load, and read back by
 * a scan. The delta store is the table's keyless rel, as a row
 * store table's rows are.
 */
#ifndef SM3_COLSTORE_H
#define SM3_COLSTORE_H

#include "../catalog/internal.h"
#include "sm2.h"
#include "sm3.h"

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace sm3 {

/*
 * The relids of a column store table's keys (../COLSTORE.md §4.3).
 * An RG lock's is a lock-table name alone.
 */
constexpr uint16_t deletes_relid = 3;
constexpr uint16_t filter_relid = 4;
constexpr uint16_t rglock_relid = 5;
constexpr uint16_t stats_relid = 6;

/*
 * The rows of a row group (../COLSTORE.md §7): the most a test may set,
 * which is the most a CG's chunk holds, and the default, fewer in a
 * debug build, so that its tests seal, compact and eliminate with few
 * rows (../../BUILDING.md).
 */
constexpr uint32_t rg_max_rows = TY_CHUNK_ITEM_MAX;
#ifdef NDEBUG
constexpr uint32_t rg_default_rows = rg_max_rows;
#else
constexpr uint32_t rg_default_rows = 1000;
#endif

/*
 * The longest varlena value a CG holds in place, in octets, its
 * varlena header not counted: a longer one goes to the annex of its
 * row group's version, and the CG holds its annex pointer
 * (../COLANNEX_PLAN.md §6).
 */
constexpr size_t col_max_value = 2048;

/* The rows of a row group of cat's tables: fewer if a test set them. */
inline uint32_t rg_rows(const catalog_t *cat) {
  const uint32_t rows = cat->rg_rows.load(std::memory_order_relaxed);
  return rows ? rows : rg_default_rows;
}

/*
 * The bytes of a row group's values before encoding, in its CGs
 * (../COLSTORE.md §7): a row group is full at rg_rows rows or at
 * rg_bytes bytes, whichever comes first. The most a test may set, and
 * the default, less in a debug build.
 */
constexpr uint64_t rg_max_bytes = uint64_t{128} << 20;
#ifdef NDEBUG
constexpr uint64_t rg_default_bytes = rg_max_bytes;
#else
constexpr uint64_t rg_default_bytes = uint64_t{1} << 20;
#endif

/* The bytes of a full row group of cat's tables: fewer if a test set them. */
inline uint64_t rg_bytes(const catalog_t *cat) {
  const uint64_t bytes = cat->rg_bytes.load(std::memory_order_relaxed);
  return bytes ? bytes : rg_default_bytes;
}

/*
 * The bytes in all of a full row group: those in place, and each
 * annexed value's length (../COLANNEX_PLAN.md §6.1). The most a test
 * may set, and the default, less in a debug build.
 */
constexpr uint64_t rg_max_total_bytes = uint64_t{4} << 30;
#ifdef NDEBUG
constexpr uint64_t rg_default_total_bytes = rg_max_total_bytes;
#else
constexpr uint64_t rg_default_total_bytes = uint64_t{16} << 20;
#endif

/* The bytes in all of a full row group of cat's tables; fewer in a test. */
inline uint64_t rg_total_bytes(const catalog_t *cat) {
  const uint64_t bytes = cat->rg_total_bytes.load(std::memory_order_relaxed);
  return bytes ? bytes : rg_default_total_bytes;
}

/* The name of the _id CG's file, among the columns' attnums. */
constexpr const char *rg_id_name = "id";

/* One CG of a row group, as its RG key records it (§4.4). */
struct rg_col_t {
  int32_t attnum = 0;    /* 0-based; -1 for the _id CG */
  uint64_t size = 0;     /* the CG file's bytes */
  uint32_t crc = 0;      /* its CRC32C */
  sm2::cg_stats_t stats; /* its zonemap */
};

/*
 * A row group's metadata: the value of its RG key. A version past 0
 * holds the rows of version 0 not in dropped, in their order
 * (../COLSTORE.md §8.1).
 */
struct rg_meta_t {
  uint32_t rows = 0;
  uint64_t id_min = 0, id_max = 0;
  std::vector<rg_col_t> cols; /* the _id CG first */
  uint32_t rows0 = 0;         /* version 0's rows; 0 in version 0 */
  std::string dropped;        /* a bit for each of rows0: not held here */
  uint64_t annex_bytes = 0;   /* the bytes of its annex's records */
};

/* The last version of a row group (../COLSTORE.md §11). */
constexpr uint32_t rg_last_version = sm1::fileset_last_ver;

/* A version of a row group, (rg_id, ver): a set's key, a job's name. */
using rg_ver_t = std::pair<uint64_t, uint32_t>;

/*
 * The rno in version to of the row at rno in version from, of one row
 * group (../COLSTORE.md §8.1): false if to does not hold the row.
 */
bool rg_map_rno(const rg_meta_t &from, uint32_t rno, const rg_meta_t &to,
                uint32_t &out);

/*
 * Encode and decode an RG key's value: 0, or -1 with the error set; decode
 * fails SM_ERR_CORRUPT. With want, a flag for each attnum, decode leaves
 * the zonemap of a column with no flag set empty, and its size and CRC as
 * they are: a table of 100 columns has 100 zonemaps, and a scan reads few.
 */
int rg_meta_encode(const rg_meta_t &meta, std::string &out);
int rg_meta_decode(std::string_view in, rg_meta_t &meta,
                   const std::vector<uint8_t> *want = nullptr);

/*
 * The rows a full row group stores in its stats key for ANALYZE; one of
 * fewer rows stores its share, rounded up (../COLSTATS_PLAN.md §3.3).
 */
constexpr uint32_t rg_stats_rows = 30;

/*
 * What ANALYZE reads of a version of a row group: the value of its stats
 * key (../COLSTATS_PLAN.md §3).
 */
struct rg_stats_t {
  /* Each CG's attnum and its sketch (ty_chunk.h), but the _id CG's. */
  std::vector<std::pair<int32_t, std::string>> sketches;
  /* Rows drawn at random: each one's rno and values (rg_row_next). */
  std::vector<std::pair<uint32_t, std::string>> rows;
};

/*
 * A cursor over the values of a row that a stats key stores, by column:
 * each one be16(length) and its bytes as its CG holds them, or 0xffff for
 * null. A row ends before the columns added after its RG was written.
 */
struct rg_row_cursor_t {
  std::string_view rest; /* the values of the columns not read yet */
};

/*
 * Read the next column's value at cur: its bytes in b, or null; absent
 * past the row's values. Returns 0, or -1 with SM_ERR_CORRUPT.
 */
int rg_row_next(rg_row_cursor_t &cur, std::string_view &b, bool &null,
                bool &absent);

/*
 * A datum_t of type for its bytes b, as a CG holds them, which it views if
 * by reference: b must then be aligned for type.
 */
sm2::datum_t to_datum(const sm2::type_t *type, std::string_view b);

/*
 * Encode and decode a stats key's value: decode returns 0, or -1 with
 * SM_ERR_CORRUPT.
 */
void rg_stats_encode(const rg_stats_t &stats, std::string &out);
int rg_stats_decode(std::string_view in, rg_stats_t &stats);

/* The key of version ver of row group rg_id's stats key: relid, rg_id, ver. */
std::string rg_stats_key(uint64_t rg_id, uint32_t ver);

/*
 * Read the stats key of version ver of row group rg_id, which the
 * transaction sees, into stats. Returns 0, or -1: SM_ERR_CORRUPT if the
 * version has none, as each has one.
 */
int col_stats(table_t *table, uint64_t rg_id, uint32_t ver, rg_stats_t &stats);

/* The file name of attnum's CG: "id" for -1, else the attnum. */
std::string rg_file_name(int32_t attnum);

/*
 * A row group being built from rows: each added row's _id and
 * values, held until rg_build_flush writes them (../COLSTORE.md
 * §9.2). A value past col_max_value goes to the annex as it is added,
 * and the row group holds its annex pointer, with its key and hash
 * for the CG (../COLANNEX_PLAN.md §6). The memory is one row group's,
 * and one long value.
 */
struct rg_build_t {
  table_t *table = nullptr;
  /* Set: the next flush writes version ver of row group rg_id, with
     these rows0 and dropped (../COLSTORE.md §11.2); rg_id 0: a new
     row group, at version 0, whose rg_id the first row draws. */
  uint64_t rg_id = 0;
  uint32_t ver = 0;
  uint32_t rows0 = 0;
  std::string dropped;
  std::vector<uint64_t> ids;
  std::vector<std::vector<std::string>> vals; /* by column */
  std::vector<std::vector<uint8_t>> nulls;    /* by column */
  /* By column: an annexed value's key, cut, and hash; else empty, 0. */
  std::vector<std::vector<std::string>> keys;
  std::vector<std::vector<uint64_t>> hashes;
  sm2::annex_writer_t annex; /* this row group's; no append: none yet */
  uint64_t bytes = 0;        /* in place, of the rows added, as row_bytes */
  uint64_t annexed = 0;      /* the lengths of the values annexed */
};

/* Begin building row groups for table. */
void rg_build_begin(rg_build_t &b, table_t *table);

/*
 * Add a row: a value out of line, in TOAST or an annex, is read back
 * first; one past col_max_value goes to this row group's annex. The
 * first row of a new row group draws its rg_id. Returns 0 or -1.
 */
int rg_build_add(rg_build_t &b, uint64_t id,
                 std::span<const sm2::datum_t> values,
                 std::span<const bool> isnull);

/*
 * Whether the rows added make a full row group: rg_rows of them,
 * rg_bytes in place, or rg_total_bytes in all (../COLSTORE.md §7,
 * ../COLANNEX_PLAN.md §6.1).
 */
bool rg_build_full(const rg_build_t &b);

/*
 * The bytes a row of def takes in a row group before encoding
 * (../COLSTORE.md §7, ../COLANNEX_PLAN.md §6.1): in place, into
 * bytes, its _id's 8 and each non-null value's, a varlena with its
 * header; in all, into total, those and each annexed value's length.
 * A value past col_max_value counts in place as its annex pointer.
 * A pointer counts as the value it names would. Returns 0, or -1 for
 * a datum sm2 cannot read.
 */
int row_bytes(const table_def_t &def, std::span<const sm2::datum_t> values,
              std::span<const bool> isnull, uint64_t &bytes, uint64_t &total);

/*
 * Write the rows added since the last flush as one row group: draw
 * its rg_id, or take b.rg_id and b.ver, write its CG files, put its filter
 * keys, its stats key and its RG key. Nothing to write is no error. Returns 0
 * or -1.
 */
int rg_build_flush(rg_build_t &b);

/* A column that rg_read_next reads in each row: its CG, and its type. */
struct rg_present_t {
  uint32_t attnum = 0;
  const sm2::cg_t *cg = nullptr; /* nullptr: its missing value */
  const sm2::type_t *type = nullptr;
};

/*
 * A row group read for a scan: its metadata, the CGs of the columns
 * the scan reads, its rows deleted, and the row it
 * is at.
 */
struct rg_read_t {
  uint64_t rg_id = 0;
  uint32_t ver = 0;
  rg_meta_t meta;
  std::vector<sm2::cg_t *> cgs; /* by column; nullptr: not read */
  /* By column: added since, no CG here, read as its missing value. */
  std::vector<uint8_t> added;
  /* The columns with a CG read or a missing value, which alone rg_read_next
     visits for each row: a wide table has few of them (ISSUE.md 2.39). */
  std::vector<rg_present_t> present;
  sm2::cg_t *ids = nullptr;     /* the _id CG; nullptr: not read */
  std::vector<uint8_t> deleted; /* col_dead's flags by rno; empty: none */
  uint32_t ndeleted = 0;        /* the rows of deleted set */

  uint32_t at = 0;
  uint32_t last = 0;   /* the rno of the row read last */
  bool nulled = false; /* the columns not in present are set to null */
};

/* Free what r holds. */
void rg_read_close(rg_read_t &r);

/*
 * Read version ver of row group rg_id, with metadata meta, for a
 * scan of table: the CGs of the columns in cols, every column if
 * cols is empty, the _id CG if with_ids, and its rows deleted at the
 * transaction's view. Returns 0 or -1.
 */
int rg_read_open(table_t *table, uint64_t rg_id, uint32_t ver, rg_meta_t meta,
                 const std::vector<uint8_t> &cols, bool with_ids, rg_read_t &r);

/*
 * The next live row of r, as datums into values and isnull, one per
 * column of the table; a column not read is null. A row with
 * keep[rno] 0 is passed over, unread, if keep is not null. 0 with id and
 * r.last set, 1 at the end, or -1. The datums view r, until its next
 * call. Every call for r has the same values and isnull, which the caller
 * does not write: the first alone sets the columns that r does not hold.
 */
int rg_read_next(table_t *table, rg_read_t &r, uint64_t &id,
                 std::span<sm2::datum_t> values, std::span<bool> isnull,
                 const uint8_t *keep = nullptr);

/*
 * Put the rows b holds into the delta store, under their _ids,
 * through insert: a bulk load's rows past its last row group
 * (../COLSTORE.md §9.2). Their annexed values are read back first:
 * a delta row holds no annex pointer. The annex, whose key is never
 * put, goes at the commit (sm1::fileset_append). Returns 0 or -1.
 */
int rg_build_to_delta(
    rg_build_t &b,
    const std::function<int(uint64_t, std::span<const sm2::datum_t>,
                            std::span<const bool>)> &insert);

/*
 * The row group part of a scan of a column store table: the row
 * groups its snapshot sees, read one at a time, each skipped when
 * the bounds prove no row of it matches, and an _id range.
 */
struct col_filter_t;

struct col_scan_t {
  table_t *table = nullptr;
  sm1::fileset_cursor_t list;      /* the row groups, at the opens' view */
  std::vector<sm1::fileset_t> rgs; /* a batch: versions, with RG keys */
  size_t next = 0;                 /* the next of the batch */
  bool open = false;
  rg_read_t rg;
  std::vector<uint8_t> cols; /* the columns read; empty: all */
  std::vector<col_bound_t> bounds;
  std::vector<uint8_t> zonemaps; /* the columns whose zonemaps it reads */
  uint64_t id_lo = 0, id_hi = UINT64_MAX;
  std::vector<sm2::datum_t> values;
  std::unique_ptr<bool[]> isnull;
  std::string tuple;
  /*
   * A filter that drops the rows of an open row group that no row
   * of its predicates meets, before they are read (tbl_scan_columns
   * with filters); it reads this scan's row groups, and match is its
   * byte for each row of the open row group.
   */
  col_filter_t *filter = nullptr; /* the scan's (scan_t) owns it */
  const uint8_t *match = nullptr;
  /*
   * The statement of its opens, if they ran in one of their own
   * (at_one_snapshot): its row groups are read at its snapshot.
   */
  std::optional<stmt_t> snapshot;
};

/*
 * Test the open row group of c by its filter, into c->match: 0, or 1
 * if no row of it can meet the filter, or -1.
 */
int col_scan_filter_rg(col_scan_t *c);

/*
 * Open the row group part of a scan, as a filter reads it: the
 * columns cols, and those of filters too, and the row groups and rows
 * that may meet filters (tbl_filter_open). The scan owns the filter.
 * Returns 0 or -1.
 */
int tbl_filter_attach(table_t *table, const col_filters_t &filters,
                      std::vector<uint8_t> cols, uint64_t first, uint64_t last,
                      col_scan_t *&out);

/* Free the filter of a scan, which does not own the scan's row groups. */
void col_scan_filter_free(col_filter_t *f);

/*
 * Test a delta row, tuple, by the filter f of a scan: keep is 0 if no
 * predicate lets it through. A long value kept apart is not tested:
 * the row is kept. Returns 0 or -1.
 */
int col_filter_delta_row(col_filter_t *f, std::string_view tuple, bool &keep);

/*
 * Open the row group part of a scan of table, at its transaction's
 * view: the columns cols, every one if empty; the rows that may meet
 * bounds; the _ids id_lo to id_hi. Returns 0 or -1.
 */
int col_scan_open(table_t *table, std::vector<uint8_t> cols,
                  std::vector<col_bound_t> bounds, uint64_t id_lo,
                  uint64_t id_hi, col_scan_t *&out);

/*
 * Open the next row group of c that may hold a row, as c->rg, and
 * set c->open: 0, 1 past the last row group, or -1. The caller
 * closes c->rg (rg_read_close) and clears c->open when it is done.
 * With with_ids false c->rg has no _id CG: the caller must be done with
 * c->rg before any call that gives a row by its _id.
 */
int col_scan_advance(col_scan_t *c, bool with_ids = true);

/*
 * The next row of the row groups: 0 with id, the row's datums and
 * null flags in c->values and c->isnull until c's next call, a
 * datum by reference pointing into the open row group; 1 past the
 * last row group; -1.
 */
int col_scan_row(col_scan_t *c, uint64_t &id);

/*
 * The next row of the row groups, as col_scan_row, and the row as
 * sm2's tuple in tuple, viewing c until its next call.
 */
int col_scan_next(col_scan_t *c, uint64_t &id, std::string_view &tuple);

/* Close the row group part of a scan; nullptr is a no-op. */
void col_scan_close(col_scan_t *c);

/* The place of c's last row. */
inline place_t col_scan_place(const col_scan_t *c) {
  return {c->rg.rg_id, c->rg.ver, c->rg.last};
}

/*
 * The bytes of the CGs of the row groups the transaction sees, their
 * long-value files included, into bytes (§7), and the rows their RG
 * keys count, deleted ones not compacted away included, into rows.
 */
int col_bytes(table_t *table, uint64_t &bytes, uint64_t &rows);

/*
 * Open a cursor over the delta store of a column store table alone,
 * in _id order, without its row groups. Close it with tbl_scanend.
 */
int tbl_scan_delta(table_t *table, scan_t *&out);

/*
 * The key of the deletes entry of version ver of row group rg_id
 * (../COLSTORE.md §4.3).
 */
std::string deletes_key(uint64_t rg_id, uint32_t ver);

/*
 * Encode a deletes entry: a format byte, the be32 count of the rows
 * deleted, and bits, the validmap: a bit a row, as long as its last bit set
 * needs. Decode one, bits viewing in: 0, or -1 with SM_ERR_CORRUPT.
 */
std::string deletes_encode(const std::vector<uint8_t> &bits);
int deletes_decode(std::string_view in, uint32_t &count,
                   std::string_view &bits);

/* The lock-table name of row group rg_id (../COLSTORE.md §4.3, §9.1). */
std::string rg_lock_key(uint64_t rg_id);

/*
 * Whether bit rno of a validmap's bytes is set: the row is deleted
 * (../COLSTORE.md §4.3).
 */
inline bool validmap_test(std::string_view bits, uint32_t rno) {
  return rno / 8 < bits.size() &&
         (static_cast<unsigned char>(bits[rno / 8]) >> (rno % 8)) & 1;
}

/*
 * The rows of version ver of row group rg_id that are deleted, as the
 * transaction sees them, by its deletes entry. Into dead, a byte for each
 * of its rows rows, TY_VEC_NOTVALID if it is deleted, else 0, or none if
 * no row is; and ndead the rows deleted. Returns 0 or -1.
 */
int col_dead(table_t *table, uint64_t rg_id, uint32_t ver, uint32_t rows,
             std::vector<uint8_t> &dead, uint32_t &ndead);

/*
 * The rows the deletes entry of version ver of row group rg_id counts, as
 * the transaction sees it, into n: 0 with no entry. Returns 0 or -1.
 */
int col_count_dead(table_t *table, uint64_t rg_id, uint32_t ver, uint32_t &n);

/*
 * The deletes of version ver of row group rg_id that the transaction
 * holds, into out, for a write that holds X on the row group
 * (../COLSTORE.md §9). At its first change of the version, read the
 * newest entry; above read committed, fail with SM_ERR_CONFLICT if the
 * transaction's view sees another. Returns 0 or -1.
 */
int col_hold_deletes(table_t *table, uint64_t rg_id, uint32_t ver,
                     rg_deletes_t *&out);

/*
 * The rows of version ver of row group rg_id, dead or not, into rows, at
 * the newest committed state: 0, or -1, also if there is no such version.
 */
int col_rows(table_t *table, uint64_t rg_id, uint32_t ver, uint32_t &rows);

/*
 * Whether place is still that of a live row at the newest committed state:
 * its version is the live one, and the row is not deleted. 1, 0 or -1.
 */
int col_live_at(table_t *table, place_t place);

/* Whether bit rno is set in bits, a bitmap a transaction holds. */
bool col_bit(const std::vector<uint8_t> &bits, uint32_t rno);

/*
 * Put row rno in the rows the transaction of s deleted, in d. It is
 * written at the end of the statement, or now if none runs. 0 or -1.
 */
int col_put_delete(session_t *s, rg_deletes_t &d, uint32_t rno);

/*
 * Write each deletes entry that the transaction of s changed and has not
 * written (../COLSTORE.md §9). Returns 0 or -1.
 */
int col_flush_deletes(session_t *s);

/* Take back the deletes made at savepoint depth d or deeper, in memory. */
void col_undo_deletes(session_t *s, int d);

/*
 * The live version of row group rg_id at the newest committed state,
 * into ver: 0, 1 if it has none, or -1. One read when it is version
 * ver on entry, and meta is left as it is. Else meta is the new
 * version's metadata, read by the key of each version.
 */
int col_newest_version(table_t *table, uint64_t rg_id, uint32_t &ver,
                       rg_meta_t &meta);

/*
 * The metadata of version ver of row group rg_id as the transaction
 * sees it: 0, 1 if it sees none, or -1. It reads that version's key
 * alone.
 */
int col_meta_seen(table_t *table, uint64_t rg_id, uint32_t ver,
                  rg_meta_t &meta);

/*
 * Erase the deletes entry of version ver of row group rg_id of table, an
 * old one RG compaction replaced in place (../COLSTORE.md §11.4), in the
 * caller's transaction: once no snapshot sees the version, as its
 * _id CG's filter key, erased in the compaction's commit, says. done
 * false, with nothing written, while one may. Returns 0 or -1.
 */
int col_cleanup(table_t *table, uint64_t rg_id, uint32_t ver, bool &done);

/*
 * The versions of row groups of table that have a deletes entry and no
 * RG key, at the newest committed state, into vers:
 * old versions a cleanup has not erased yet, whose hints a restart
 * lost (../COLSTORE.md §11.4). Returns 0 or -1.
 */
int col_orphans(table_t *table, std::set<rg_ver_t> &vers);

/*
 * A row of a row group kept after the row group is closed: a datum and a
 * null flag for each column. A by-reference datum points into bytes. It
 * is no tuple, so it has no limit on its length (../COLSTORE.md §12.3).
 */
struct row_copy_t {
  std::vector<sm2::datum_t> values;
  std::unique_ptr<bool[]> isnull;
  std::string bytes;
};

/*
 * Copy a row of a table defined by def, values and isnull one each a
 * column, into out, whose buffers are reused. values may not point into
 * out. Returns 0 or -1.
 */
int row_copy(const table_def_t &def, const sm2::datum_t *values,
             const bool *isnull, row_copy_t &out);

/*
 * Look up row id in the row groups the transaction sees
 * (../COLSTORE.md §8): the place of its live copy into place, and,
 * with row, a copy of its row there. Of a version, it reads the _id
 * filter, then the _id CG alone, and its deletes entry;
 * every CG only of the version that holds the row live. 0, 1 if no
 * row group holds it live, or -1.
 */
int col_lookup(table_t *table, uint64_t id, place_t &place, row_copy_t *row);

/*
 * The place of row id's live copy in a row group, at the newest
 * committed state, not the transaction's snapshot: a writer follows
 * a row the seal moved (../COLSTORE.md §10.2). 0 with place set, 1
 * if no row group holds it, or -1.
 */
int col_find_latest(table_t *table, uint64_t id, place_t &place);

/*
 * col_find_latest, as the transaction sees it: the place its own
 * reads give the row, which a writer marks deleted when it
 * wrote the row at another (../COLSTORE.md §9). 0, 1, or -1.
 */
int col_find_seen(table_t *table, uint64_t id, place_t &place);

/*
 * A test's hook: called by a column store table's write by _id after
 * its write in the delta store failed, before it looks for the row in
 * the row groups, so a test can run a move there, an elimination.
 * Empty, but in a test.
 */
extern std::function<void()> col_write_hook;

/*
 * A test's hook: called by a column store table's write by _id after it
 * found the row's place in a row group, under its locks, so a test
 * can try a move there, an elimination. Empty, but in a test.
 */
extern std::function<void()> col_found_hook;

/*
 * A test's hook: called by a column store table's scan between its two
 * opens, of the row group list and of the delta store, and by its
 * sample between the two reads, so a test can run a seal there. Empty,
 * but in a test.
 */
extern std::function<void()> col_open_hook;

/*
 * A test's hook: called by col_meta_seen, so a test can count the
 * reads of a version's metadata a write makes. Empty, but in a test.
 */
extern std::function<void()> col_meta_hook;

/*
 * End the statement that a call ran in, which returned rc: outer resumes.
 * A failed call keeps its error, as the end of a statement whose
 * transaction the call aborted fails too. Returns rc, or -1.
 */
inline int end_keeping(session_t *s, const stmt_t &outer, int rc) {
  if (rc >= 0) {
    return stmt_end(s, outer) != 0 ? -1 : rc;
  }
  const sm1::errnum_t e = sm1::errnum();
  const std::string msg = sm1::errmsg();
  (void)stmt_end(s, outer);
  return sm1::seterr(e, msg);
}

/*
 * Run open, which opens a column store table's row group list and its
 * delta store, at one snapshot (ISSUE.md 1.24, 1.25). Under READ
 * COMMITTED with no statement, each read takes the newest state, and a
 * seal between the two opens would lose rows or give them twice.
 * 1. With a statement running, or at another level, run open: its
 *    snapshot is the transaction's.
 * 2. Else begin a statement inside, and run open in it. The delta
 *    store's cursor keeps the statement's snapshot.
 * 3. Keep the statement in keep, if given, for the later reads of the
 *    row groups (at_snapshot).
 * 4. End the statement.
 * Returns open's result, 0 or -1.
 */
template <typename F>
int at_one_snapshot(session_t *s, F open,
                    std::optional<stmt_t> *keep = nullptr) {
  // 1. A snapshot already.
  if (s->level != sm1::xctlevel_t::read_committed || s->stmt_pinned) {
    return open();
  }
  // 2. A statement of its own.
  stmt_t outer;
  if (stmt_begin(s, outer) != 0) {
    return -1;
  }
  int rc = open();
  // 3. The statement, saved as a statement begun inside it saves it.
  stmt_t inner;
  if (rc == 0 && keep && stmt_begin(s, inner) != 0) {
    rc = -1;
  }
  if (rc == 0 && keep) {
    *keep = inner;
  }
  // 4. The outer state again.
  return end_keeping(s, outer, rc);
}

/*
 * Run f at snapshot, a statement at_one_snapshot() kept: the row group
 * reads of a scan opened with no statement see what its opens saw.
 * Returns f's result, or -1.
 */
template <typename F>
int at_snapshot(session_t *s, const stmt_t &snapshot, F f) {
  stmt_t outer;
  if (stmt_begin(s, outer) != 0) {
    return -1;
  }
  // The end of a statement puts back the state it is given: here, the
  // kept one.
  const int rc = stmt_end(s, snapshot) != 0 ? -1 : f();
  return end_keeping(s, outer, rc);
}

/*
 * Compact version ver of row group rg_id of table, below the last, into its
 * next version (../COLSTORE.md §11.2), in the caller's transaction, at the
 * newest committed state: its live rows alone, in their order; then the
 * version's RG key, filter keys and stats key erased. A writer of the row group
 * makes it give up, done false, with nothing left written; a holder of a row's
 * lock, on its _id, does not. Returns 0 or -1.
 */
int col_compact(table_t *table, uint64_t rg_id, uint32_t ver, bool &done);

/* Put a live row of an eliminated row group into the delta store. */
using movein_fn = std::function<int(uint64_t id, std::span<const sm2::datum_t>,
                                    std::span<const bool>)>;

/*
 * Eliminate version ver of row group rg_id of table, its newest
 * (../COLSTORE.md §11.3), in the caller's transaction, at the newest
 * committed state: each live row given to movein, which puts it into
 * the delta store under its _id as a moved-in version; then the RG
 * key, filter keys and stats key erased. Its deletes entry stays for the
 * snapshots that see it. A writer of the row group, or a holder of a
 * live row's lock, makes it give up, done false, with nothing left
 * written. Returns 0 or -1.
 */
int col_eliminate(table_t *table, uint64_t rg_id, uint32_t ver,
                  const movein_fn &movein, bool &done);

/*
 * Count rows put into table oid's delta store, and their bytes as
 * row_bytes counts them; at a full row group's rows or bytes the
 * table is queued for its seal (sealer.cc). A no-op with no sealer.
 * commit_ts is the commit_ts of the transaction that put the rows
 * (sm1::committed_ts), 0 if not known. A seal job's scan sees the rows
 * of a commit_ts at or below its cut, and counts them itself, so they
 * are not counted again (dg issue 91).
 */
void sealer_count(const catalog_t *cat, uint64_t oid, const col_delta_t &d,
                  uint64_t commit_ts);

/*
 * For tests: cat's seal job calls fn before each attempt. An fn that
 * returns -1, with the error set, fails the attempt in tbl_seal's
 * place. A no-op with no sealer.
 */
void sealer_test_before_seal(const catalog_t *cat, std::function<int()> fn);

/*
 * tbl_seal (sm3.h), and with too few rows, found is the rows, bytes and
 * total bytes the delta store holds: the sealer counts them again.
 * at_scan, if set, runs with the table locked, in a statement whose
 * snapshot the scan of the delta store reads at, before the scan takes
 * it (sm1::stmt_snapshot): a failure ends the seal. With locked, the call
 * does not wait for the table's lock: locked is true, and nothing done, if
 * another transaction holds it.
 */
int tbl_seal(session_t *session, uint64_t oid, bool &sealed, col_delta_t &found,
             const std::function<int()> &at_scan, bool *locked = nullptr);

/*
 * Forget what cat's sealer keeps of table oid, whose drop is committed and
 * in the shared catalog. A count that comes later is passed over.
 */
void sealer_forget(const catalog_t *cat, uint64_t oid);

/* For tests: the tables cat's sealer keeps counts of. */
size_t sealer_tables(const catalog_t *cat);

/* Queue version ver of row group rg_id of table oid for its compaction. */
void sealer_enqueue_rg(const catalog_t *cat, uint64_t oid, uint64_t rg_id,
                       uint32_t ver);

/* Queue table oid for its seal; a no-op with no sealer. */
void sealer_enqueue(const catalog_t *cat, uint64_t oid);

} // namespace sm3

#endif /* SM3_COLSTORE_H */
