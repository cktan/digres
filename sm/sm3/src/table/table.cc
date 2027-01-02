/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * table.cc -- an open table and its writes (../INDEXBUILD.md §2): the
 * row's write, then each index the write changes, with the old
 * entries computed from the image the row's write hands back. A
 * row is named by its key: its primary key in a table that has
 * one, else its _id (../CLUSTER.md §2). A datum the row holds out
 * of line (sm2's TOAST) is fetched where an index needs its value,
 * and an old row's are erased only once the indexes are fixed.
 */

#include "../catalog/internal.h"
#include "../colstore/colstore.h"
#include "pin.h"
#include "sm0_defer.h"
#include "sm_sys.h"

#include "ty_vec.h"
#include <bit>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

/*
 * A bulk load into a table (BULKLOAD.md §5, §13). load is sm1's
 * loader on the table's store while the rows go to it, and nullptr
 * once they go by tbl_insert: from the start, into a table that
 * had rows, or from the first row a load does not take.
 */
struct sm3::loader_t {
  table_t *table = nullptr;
  sm1::loader_t *load = nullptr;
  size_t heap = 0;             /* the stream of the table's rows */
  std::vector<size_t> streams; /* the stream of each index, in order */
  /* A tree's stream of pages, by index; no_pages for any other. */
  std::vector<size_t> pages;
  /* A column store table's row groups being built (../COLSTORE.md §9.2). */
  std::unique_ptr<rg_build_t> rg;
};

namespace {

/* An index of a load that is not a tree built whole: no page stream. */
constexpr size_t no_pages = SIZE_MAX;

} // namespace

struct sm3::table_t {
  session_t *session;
  std::shared_ptr<const table_def_t> def; /* held under the table-oid lock */
  bool writable;                          /* the lock covers intent_exclusive */
  bool exclusive;                         /* the lock is exclusive */
  bool fresh;                             /* made by this transaction */
  bool settled = false; /* the btree reaper's: no transaction, no lock */
  sm2::rel_t *rel = nullptr;
  /* One per def->indexes, in order: nullptr until use_index opens it. */
  std::vector<sm2::index_t *> indexes;
  /*
   * Each index's state as the session saw it when the table was
   * opened. One that has changed since is seen late, as pending,
   * which is always safe: the index is maintained, and not scanned.
   */
  std::vector<sm3::index_state_t> states;
  uint64_t states_epoch = 0; /* cat_epoch when states was read */
  std::string col_row; /* a row group's row read last, by a read with no pin */
};

namespace sm3 {
static int use_index(table_t *table, size_t i);
}

namespace {

/* A row's values and null flags, as a write takes or a tuple gives. */
struct vals_t {
  std::span<const sm2::datum_t> d;
  std::span<const bool> null;
};

/* The values of the columns atts of a row, in atts' order. */
struct picked_t {
  /* Pick the columns atts out of r. */
  picked_t(const vals_t &r, const std::vector<int32_t> &atts)
      : m_null(new bool[atts.size()]) {
    for (size_t i = 0; i < atts.size(); i++) {
      m_d.push_back(r.d[atts[i]]);
      m_null[i] = r.null[atts[i]];
    }
  }

  std::span<const sm2::datum_t> d() const { return m_d; }
  std::span<const bool> null() const { return {m_null.get(), m_d.size()}; }

private:
  std::vector<sm2::datum_t> m_d;
  std::unique_ptr<bool[]> m_null;
};

/* A tuple deformed under a table's schema; it views the tuple. */
struct deformed_t {
  /* Make room for n attributes. */
  explicit deformed_t(size_t n) : d(n), null(new bool[n]), n(n) {}

  vals_t row() const { return {d, {null.get(), n}}; }

  std::vector<sm2::datum_t> d;
  std::unique_ptr<bool[]> null;
  size_t n;
};

/*
 * A row's values, copied so that those out of line can be fetched
 * in place: own holds the fetched ones, which d then points at.
 */
struct image_t {
  /* Copy r's datums; its null flags are borrowed. */
  explicit image_t(const vals_t &r) : d(r.d.begin(), r.d.end()), null(r.null) {
    // A fetched value must not move once a datum points at it.
    own.reserve(d.size());
  }

  vals_t row() const { return {d, null}; }

  std::vector<sm2::datum_t> d;
  std::span<const bool> null;
  std::vector<std::string> own;
};

/* Whether column att of the row r is a TOAST pointer, not a value. */
bool is_pointer(const sm3::table_def_t &def, const vals_t &r, int32_t att) {
  return !r.null[att] && def.schema[att].type->len < 0 &&
         *static_cast<const char *>(sm2::datum_to_ptr(r.d[att])) ==
             sm2::varlena_toast;
}

/*
 * The pointer column att of r is, as its varlena: a TOAST pointer, or
 * an annex pointer, by its vartag.
 */
std::string_view pointer_of(const vals_t &r, int32_t att) {
  const char *p = static_cast<const char *>(sm2::datum_to_ptr(r.d[att]));
  return {p, static_cast<uint8_t>(p[1]) == sm2::annex_tag ? sm2::annex_ptr_len
                                                          : sm2::toast_ptr_len};
}

/* Whether mode lets its holder write the table's rows. */
bool covers_write(sm1::lockmode_t mode) {
  return mode == sm1::SM_LOCKMODE_IX || mode == sm1::SM_LOCKMODE_SIX ||
         mode == sm1::SM_LOCKMODE_EX;
}

/* Fail unless t was opened to write. */
int need_writable(const sm3::table_t *t) {
  return t->writable ? 0
                     : sm1::seterr(sm1::SM_ERR_INVALID,
                                   "table: opened to read, not to write");
}

/*
 * Fail with SM_ERR_NOTNULL if the row of t has a NULL in a column
 * declared NOT NULL: the one constraint sm3 enforces, before the
 * row is written, so nothing is half done (../INDEXBUILD.md §2). The
 * first such column is in sm1::errattnum().
 */
int need_not_null(const sm3::table_t *t, std::span<const bool> isnull) {
  const std::vector<sm3::column_def_t> &cols = t->def->columns;
  for (size_t i = 0; i < cols.size() && i < isnull.size(); i++) {
    if (cols[i].not_null && isnull[i]) {
      sm1::seterr(sm1::SM_ERR_NOTNULL, "null value in column " + cols[i].name +
                                           " of " + t->def->name +
                                           ", which is NOT NULL");
      sm1::setattnum(static_cast<int32_t>(i));
      return -1;
    }
  }
  return 0;
}

/* The values resolve_annex gives in place of a row's. */
struct resolved_t {
  std::vector<sm2::datum_t> d;
  std::vector<std::string> own;
};

/*
 * The values of a row that a column store table's delta store takes:
 * an annex pointer, as an update gives back for a column it leaves
 * alone, is read, and its value takes its place, as a delta row never
 * holds one (../COLANNEX_PLAN.md §6). values then views out's datums;
 * with no annex pointer, the common case, it stays as it is.
 * Returns 0 or -1.
 */
int resolve_annex(sm3::table_t *t, std::span<const sm2::datum_t> &values,
                  std::span<const bool> isnull, resolved_t &out) {
  if (!t->def->column_store) {
    return 0;
  }
  const std::vector<sm3::column_def_t> &cols = t->def->columns;
  for (size_t i = 0; i < cols.size() && i < values.size(); i++) {
    const sm3::column_def_t &c = cols[i];
    if (c.dropped || c.type->len >= 0 || (i < isnull.size() && isnull[i])) {
      continue;
    }
    std::string_view bytes;
    if (sm2::datum_bytes(c.type, c.typmod, values[i], bytes) != 0) {
      return -1;
    }
    sm2::annex_ptr_t p;
    if (!sm2::parse_annex_ptr(bytes, p)) {
      continue;
    }
    // Room for every column, so no value moves as another is added.
    if (out.d.empty()) {
      out.d.assign(values.begin(), values.end());
      out.own.reserve(cols.size());
    }
    std::string full;
    if (sm3::tbl_fetch(t, bytes, full) != 0) {
      return -1;
    }
    out.own.push_back(sm2::make_varlena(full));
    out.d[i] = sm2::datum_from_ptr(out.own.back().data());
  }
  if (!out.d.empty()) {
    values = out.d;
  }
  return 0;
}

/*
 * Count a row of t put into its delta store toward its seal, with
 * its bytes, at the commit (../COLSTORE.md §10.4).
 */
int count_delta(sm3::table_t *t, std::span<const sm2::datum_t> values,
                std::span<const bool> isnull) {
  uint64_t n = 0, total = 0;
  if (sm3::row_bytes(*t->def, values, isnull, n, total) != 0) {
    return -1;
  }
  sm3::col_delta_t &d = sm3::counts_here(t->session).inserts[t->def->oid];
  d.rows++;
  d.bytes += n;
  d.total += total;
  return 0;
}

/* A non-null datum's native bytes: a varlena's without its header. */
int native(const sm2::type_t *type, int32_t typmod, const sm2::datum_t &d,
           std::string_view &out) {
  if (sm2::datum_bytes(type, typmod, d, out) != 0) {
    return -1;
  }
  if (type->len < 0) {
    out = sm2::varlena_payload(out);
  }
  return 0;
}

/*
 * Whether values of type that compare equal may differ in what an index's
 * entry holds: a float's 0 and -0 share a key, and the entry says which.
 */
bool by_bytes(const sm2::type_t *type) {
  return &sm2::type_float4 == type || &sm2::type_float8 == type;
}

/*
 * Whether the columns atts of a row are the same before and after:
 * 1 if each compares equal by its type's cmp, or with by_cmp off
 * holds the same bytes, 0 if not, -1 on error. A column out of
 * line in either is the same only if both hold one pointer.
 */
int cols_same(const sm3::table_def_t &def, const std::vector<int32_t> &atts,
              const vals_t &before, const vals_t &after, bool by_cmp) {
  for (int32_t att : atts) {
    // An expression has no column here; the evaluator answers for it.
    if (att < 0) {
      continue;
    }
    if (before.null[att] || after.null[att]) {
      if (before.null[att] && after.null[att]) {
        continue;
      }
      return 0;
    }
    // Out of line: one pointer both times is one datum, unchanged.
    // Anything else is taken as changed, with no fetch; the caller
    // fetches before it compares what the index holds.
    bool pb = is_pointer(def, before, att), pa = is_pointer(def, after, att);
    if (pb || pa) {
      if (pb && pa && pointer_of(before, att) == pointer_of(after, att)) {
        continue;
      }
      return 0;
    }
    const sm2::attribute_t &a = def.schema[att];
    std::string_view b, c;
    if (native(a.type, a.typmod, before.d[att], b) != 0 ||
        native(a.type, a.typmod, after.d[att], c) != 0) {
      return -1;
    }
    if (by_cmp && !by_bytes(a.type) ? a.type->cmp(b, c, a.typmod) != 0
                                    : b != c) {
      return 0;
    }
  }
  return 1;
}

/*
 * Whether index x's entry for a row is the same before and after,
 * told from the row's columns alone: 1 if its key columns compare
 * equal by their types' cmp, and its INCLUDE columns and the
 * columns its predicate and expressions read hold the same bytes;
 * 0 if not; -1 on error. The key folds what cmp calls equal, so cmp
 * decides it. An INCLUDE column is stored as written, and what the
 * host makes of a column it reads is the host's, so only their
 * bytes do.
 */
int unchanged(const sm3::table_def_t &def, const sm3::index_def_t &x,
              const vals_t &before, const vals_t &after) {
  int rc = cols_same(def, x.key_attnums, before, after, true);
  if (rc == 1) {
    rc = cols_same(def, x.include_attnums, before, after, false);
  }
  if (rc == 1) {
    rc = cols_same(def, x.reads, before, after, false);
  }
  return rc;
}

/* Note the state of each index of t, as its session sees it now. */
void load_states(sm3::table_t *t) {
  // Noted first: a publish during the reads shows at the next open.
  t->states_epoch = sm3::cat_epoch(t->session);
  t->states.clear();
  for (const sm3::index_def_t &x : t->def->indexes) {
    t->states.push_back(sm3::cat_index_state(t->session, x.oid));
  }
}

/*
 * Whether writes maintain index i of t: all but one whose build
 * failed, and the primary key, whose entries are the rows.
 */
bool maintained(const sm3::table_t *t, size_t i) {
  return t->states[i] != sm3::index_state_t::failed &&
         !t->def->indexes[i].primary;
}

/*
 * Whether a new row's entry in index i of t can go in the row's own
 * write: a non-unique LSM entry's key ends with its row's, so no one
 * else writes it (../INSERT_BATCH_PLAN.md).
 */
bool entry_with_row(const sm3::table_t *t, size_t i) {
  const sm3::index_def_t &x = t->def->indexes[i];
  return maintained(t, i) && !x.tree && !x.unique;
}

/*
 * A write of a row that failed: -1, and for a key the primary key
 * holds already, the index in sm1::errdup(), as add_entry says it.
 */
int row_failed(const sm3::table_t *t) {
  const sm3::index_def_t *pk = sm3::primary_of(*t->def);
  if (pk && sm1::errnum() == sm1::SM_ERR_DUPKEY) {
    sm1::setdup({pk->oid, {}});
  }
  return -1;
}

/*
 * An index's entry for one row image: whether the row is in the
 * index, and its key. own holds the values the evaluator gave,
 * which the key points into.
 */
struct entry_t {
  bool belongs = true;
  std::vector<std::string> own;
  std::vector<sm2::datum_t> key;
  std::unique_ptr<bool[]> key_null;
  size_t key_cap = 0;               /* key_null's room */
  std::unique_ptr<bool[]> own_null; /* the evaluator's null flags */
  size_t own_cap = 0;               /* own_null's room */

  std::span<const sm2::datum_t> d() const { return key; }
  std::span<const bool> null() const { return {key_null.get(), key.size()}; }
};

/*
 * Ask the host's evaluator about a row of values r. The evaluator
 * may not throw, and its type, a std::function, cannot say so:
 * asked from here, one that throws ends the process, where it
 * would otherwise unwind through a write or a build.
 */
int ask_evaluator(const sm3::index_eval_fn &eval, const sm3::table_def_t &def,
                  const sm3::index_def_t &x, const vals_t &r, bool &belongs,
                  std::vector<std::string> &own,
                  std::span<bool> own_null) noexcept {
  return eval(def, x, r.d, r.null, belongs, own, own_null);
}

/*
 * Index i's entry for a row of values r. A plain key column is
 * read from r; whether the row belongs, and each key column that
 * is an expression, are the evaluator's, which is shown r
 * (../INDEXBUILD.md §2).
 */
int make_entry(const sm3::table_t *t, size_t i, const vals_t &r, entry_t &e) {
  const sm3::index_def_t &x = t->def->indexes[i];
  size_t n = x.key_attnums.size(), nexpr = 0;
  for (int32_t att : x.key_attnums) {
    nexpr += att < 0;
  }
  // An entry made again keeps its arrays: a tree's recheck makes one
  // a row.
  e.belongs = true;
  e.key.assign(n, 0);
  if (!e.key_null || e.key_cap < n) {
    e.key_null.reset(new bool[n]());
    e.key_cap = n;
  }
  std::fill(e.key_null.get(), e.key_null.get() + n, false);
  // The evaluator's flags, kept as the key's are; a plain key has
  // none to make.
  if (nexpr > 0 && (!e.own_null || e.own_cap < nexpr)) {
    e.own_null.reset(new bool[nexpr]);
    e.own_cap = nexpr;
  }
  bool *own_null = e.own_null.get();
  if (nexpr > 0) {
    std::fill(own_null, own_null + nexpr, false);
  }
  if (!x.eval.empty()) {
    const sm3::index_eval_fn &eval = t->session->cat->eval;
    if (!eval) {
      return sm1::seterr(sm1::SM_ERR_INVALID,
                         "table: index " + x.name +
                             " is evaluated by the host, and the catalog "
                             "has no evaluator");
    }
    e.own.assign(nexpr, std::string());
    // The host's answer; its failure is this call's.
    if (ask_evaluator(eval, *t->def, x, r, e.belongs, e.own,
                      {own_null, nexpr}) != 0) {
      return -1;
    }
    if (!e.belongs) {
      return 0;
    }
  }
  size_t k = 0;
  for (size_t j = 0; j < n; j++) {
    int32_t att = x.key_attnums[j];
    if (att >= 0) {
      e.key[j] = r.d[att];
      e.key_null[j] = r.null[att];
      continue;
    }
    e.key_null[j] = own_null[k];
    if (!own_null[k]) {
      // The value's bytes as sm2::datum_bytes would give them: a
      // by-value type's inside the datum, any other's pointed at.
      const sm2::key_column_t &c = x.key[j];
      const std::string &b = e.own[k];
      int32_t width = sm2::datum_width(c.type, c.typmod);
      if (b.empty() || (width > 0 && b.size() != static_cast<size_t>(width))) {
        return sm1::seterr(sm1::SM_ERR_INVALID,
                           "table: the evaluator gave index " + x.name +
                               " a value of the wrong width");
      }
      if (c.type->byval) {
        memcpy(&e.key[j], b.data(), b.size());
      } else {
        e.key[j] = sm2::datum_from_ptr(b.data());
      }
    }
    k++;
  }
  return 0;
}

/* Whether two entries of index x have equal keys: 1, 0, or -1 on error. */
int keys_equal(const sm3::index_def_t &x, const entry_t &a, const entry_t &b) {
  for (size_t j = 0; j < x.key.size(); j++) {
    if (a.key_null[j] || b.key_null[j]) {
      if (a.key_null[j] && b.key_null[j]) {
        continue;
      }
      return 0;
    }
    const sm2::key_column_t &c = x.key[j];
    std::string_view p, q;
    if (native(c.type, c.typmod, a.key[j], p) != 0 ||
        native(c.type, c.typmod, b.key[j], q) != 0) {
      return -1;
    }
    if (by_bytes(c.type) ? p != q : c.type->cmp(p, q, c.typmod) != 0) {
      return 0;
    }
  }
  return 1;
}

int unique_tree_insert(sm3::table_t *t, size_t i, const entry_t &e,
                       const picked_t &inc, std::string_view row);

int tree_find(sm3::table_t *t, size_t i, const entry_t &e, bool now,
              uint64_t &found, std::string &row);

/*
 * Add index i's entry e for the row r with key row. A
 * key the index holds already is SM_ERR_DUPKEY, with the index in
 * sm1::errdup().
 */
int add_entry(sm3::table_t *t, size_t i, const entry_t &e, const vals_t &r,
              std::string_view row) {
  if (sm3::use_index(t, i) != 0) {
    return -1;
  }
  picked_t inc(r, t->def->indexes[i].include_attnums);
  const sm3::index_def_t &x = t->def->indexes[i];
  if ((x.tree && x.unique ? unique_tree_insert(t, i, e, inc, row)
                          : sm2::idx_insert(t->indexes[i], e.d(), e.null(), row,
                                            inc.d(), inc.null())) == 0) {
    return 0;
  }
  // Which index has the key, for the host to say it.
  if (sm1::errnum() == sm1::SM_ERR_DUPKEY) {
    sm1::setdup({t->def->indexes[i].oid, {}});
  }
  return -1;
}

/*
 * Remove index i's entry e for the row with key row.
 * While the index is pending, an entry that is not there is no
 * error: the build has not reached the row (../INDEXBUILD.md §2).
 */
int remove_entry(sm3::table_t *t, size_t i, const entry_t &e,
                 std::string_view row) {
  if (sm3::use_index(t, i) != 0) {
    return -1;
  }
  if (sm2::idx_delete(t->indexes[i], e.d(), e.null(), row) == 0) {
    return 0;
  }
  return t->states[i] == sm3::index_state_t::pending &&
                 sm1::errnum() == sm1::SM_ERR_NOTFOUND
             ? 0
             : -1;
}

/*
 * Fetch the columns atts of row that are out of line, in place: a
 * TOAST pointer or an annex pointer among them becomes its value. An
 * expression's place, below 0, is no column.
 */
int fetch_cols(sm3::table_t *t, image_t &row,
               const std::vector<int32_t> &atts) {
  for (int32_t att : atts) {
    if (att < 0 || !is_pointer(*t->def, row.row(), att)) {
      continue;
    }
    std::string value;
    std::string_view ptr = pointer_of(row.row(), att);
    sm2::annex_ptr_t ap;
    if (sm2::parse_annex_ptr(ptr, ap)
            ? sm2::annex_fetch(t->session->sm1, ap, value) != 0
            : (t->settled ? sm2::toast_fetch_settled(t->rel, ptr, value)
                          : sm2::toast_fetch(t->rel, ptr, value)) != 0) {
      return -1;
    }
    row.own.push_back(sm2::make_varlena(value));
    row.d[att] = sm2::datum_from_ptr(row.own.back().data());
  }
  return 0;
}

/*
 * Fetch what index x needs of row: its key columns, whose values
 * make the key; its INCLUDE columns, so that an entry never holds
 * a pointer; and the columns its evaluator reads, which is shown
 * values (../INDEXBUILD.md §2).
 */
int fetch_for(sm3::table_t *t, const sm3::index_def_t &x, image_t &row) {
  return fetch_cols(t, row, x.key_attnums) != 0 ||
                 fetch_cols(t, row, x.include_attnums) != 0 ||
                 fetch_cols(t, row, x.reads) != 0
             ? -1
             : 0;
}

} // namespace

namespace sm3 {

namespace {

/*
 * Open table's rel on the store its definition names: the rows keyed
 * by the primary key, if it has one, which is read as an index of the
 * rows. Its indexes open at their first use (use_index).
 */
int open_rels(table_t *table) {
  const table_def_t &def = *table->def;
  sm1::session_t *s = table->session->sm1;
  // The sequence its TOAST ids come from, made with every table, or
  // none unless the host reads TOAST pointers; named, never read.
  std::string_view toast_seq =
      table->session->cat->toast ? std::string_view(def.toast_seq) : "";
  const index_def_t *pk = primary_of(def);
  sm2::rel_key_t key;
  if (pk) {
    key = {pk->key, pk->key_attnums};
  }
  // The definition's layouts, made once with it, which the table
  // keeps alive by holding the definition.
  if (sm2::rel_open_desc(s, def.storeid, heap_relid, def.desc, key, def.id_seq,
                         toast_seq, table->rel) != 0) {
    return -1;
  }
  // So that an update judges, under the row's latch, whether it kept
  // the key a KS lock guards (../LOCKMGR.md §1.13).
  sm2::rel_set_key_columns(table->rel, def.key_columns);
  table->indexes.assign(def.indexes.size(), nullptr);
  return 0;
}

/* Close table's rel and the indexes it opened, leaving it with neither. */
void close_rels(table_t *table) {
  for (sm2::index_t *ix : table->indexes) {
    sm2::idx_close(ix);
  }
  table->indexes.clear();
  sm2::rel_close(table->rel);
  table->rel = nullptr;
}

/*
 * Open the rel of def in place of table's, and close the old one.
 * On a failure the handle keeps the old rel and definition, and is
 * never left with none.
 */
int swap_rels(table_t *table, std::shared_ptr<const table_def_t> def) {
  table_t old = {};
  old.rel = std::exchange(table->rel, nullptr);
  old.indexes = std::exchange(table->indexes, {});
  old.def = std::exchange(table->def, std::move(def));
  load_states(table);
  if (open_rels(table) != 0) {
    table->rel = old.rel;
    table->indexes = std::move(old.indexes);
    table->def = std::move(old.def);
    load_states(table);
    return -1;
  }
  close_rels(&old);
  return 0;
}

/*
 * Refuse a column store table to a SERIALIZABLE transaction
 * (../COLSTORE.md §9.1): it takes no SIREAD lock, so it cannot be
 * part of one. Returns 0 or -1.
 */
int refuse_serializable(const session_t *session, const table_def_t &def) {
  if (def.column_store && session->level == sm1::xctlevel_t::serializable) {
    return sm1::seterr(sm1::SM_ERR_UNSUPPORTED,
                       "a column store table cannot be used in a "
                       "SERIALIZABLE transaction");
  }
  return 0;
}

/*
 * Lock the table, waiting for it or not, then open its heap: 0, or 1
 * with nothing taken if the lock would have waited, or -1.
 */
int open_table(session_t *session, uint64_t oid, sm1::lockmode_t mode,
               bool wait, table_t *&out) {
  std::unique_ptr<table_t, void (*)(table_t *)> t(new table_t, tbl_close);
  // Take the table-oid lock, so the definition holds to commit.
  bool fresh = false;
  int rc = wait ? cat_lock_table(session, oid, mode, t->def, &fresh)
                : cat_trylock_table(session, oid, mode, t->def, &fresh);
  if (rc != 0) {
    return rc;
  }
  if (refuse_serializable(session, *t->def) != 0) {
    return -1;
  }
  t->session = session;
  t->writable = covers_write(mode);
  t->exclusive = mode == sm1::SM_LOCKMODE_EX;
  // No committed definition: this transaction made the table, and
  // no other can see it or its rows. The lock's lookup said.
  t->fresh = fresh;
  load_states(t.get());
  if (open_rels(t.get()) != 0) {
    return -1;
  }
  out = t.release();
  return 0;
}

} // namespace

/*
 * Open index i of table, if nothing has yet: a table opens an index
 * at its first use, so a read by the primary key opens no other. Every
 * read of table->indexes[i] comes after this. A failure is the
 * caller's, as a failed call of the operation that needed the index.
 */
static int use_index(table_t *table, size_t i) {
  if (nullptr != table->indexes[i]) {
    return 0;
  }
  const table_def_t &def = *table->def;
  const index_def_t &x = def.indexes[i];
  sm2::index_t *ix = nullptr;
  if ((x.primary ? sm2::idx_open_primary_layout(table->rel, *x.layout,
                                                x.include_attnums, ix)
                 : sm2::idx_open_layout(table->session->sm1, def.storeid,
                                        x.relid, x.key, x.unique, *x.layout,
                                        sm2::rel_keyed(table->rel), ix,
                                        x.tree)) != 0) {
    return -1;
  }
  // A leaf that needs reaping is queued by whoever finds it. A
  // temporary table's cannot be: the btree reaper cannot read its rows.
  btree_reaper_t *btree_reaper = table->session->cat->btree_reaper.get();
  if (nullptr != btree_reaper && x.tree && nsp_temp != def.nspoid) {
    sm2::idx_set_leaf_note(ix, btree_reaper_note, btree_reaper);
  }
  table->indexes[i] = ix;
  return 0;
}

/* Lock the table, then open its heap and every index; see sm3.h. */
int tbl_open(session_t *session, uint64_t oid, sm1::lockmode_t mode,
             table_t *&out) {
  return open_table(session, oid, mode, true, out);
}

/* As tbl_open, if the table-oid lock is free now; see sm3.h. */
int tbl_tryopen(session_t *session, uint64_t oid, sm1::lockmode_t mode,
                table_t *&out) {
  return open_table(session, oid, mode, false, out);
}

/*
 * Open a table again from a parked handle; see sm3.h.
 * 1. Take the table-oid lock, and read the definition under the
 *    catalog's mutex. A commit of DDL releases this lock before it
 *    publishes, so only that read sees the new definition.
 * 2. Set what belongs to this transaction: the mode, and fresh.
 * 3. With a new definition, make the rel and the indexes again.
 * 4. With the same one, read the indexes' states only if the catalog
 *    has moved, or this transaction has DDL of its own.
 */
int tbl_reopen(table_t *table, sm1::lockmode_t mode, bool wait) {
  session_t *session = table->session;
  const uint64_t oid = table->def->oid;
  std::shared_ptr<const table_def_t> def;
  bool fresh = false;
  int rc = wait ? cat_lock_table(session, oid, mode, def, &fresh)
                : cat_trylock_table(session, oid, mode, def, &fresh);
  if (rc != 0) {
    return rc;
  }
  // A parked handle comes back in a transaction of any level.
  if (refuse_serializable(session, *def) != 0) {
    return -1;
  }
  table->writable = covers_write(mode);
  table->exclusive = mode == sm1::SM_LOCKMODE_EX;
  table->fresh = fresh;
  if (def != table->def) {
    return swap_rels(table, std::move(def));
  }
  uint64_t epoch = cat_epoch(session);
  if (epoch_own == epoch || epoch != table->states_epoch) {
    load_states(table);
  }
  return 0;
}

/* Make a table ready for tbl_reopen; see sm3.h. */
bool tbl_park(table_t *table) {
  if (table->fresh || nsp_temp == table->def->nspoid) {
    return false;
  }
  sm2::rel_idle(table->rel);
  return true;
}

/* Close the heap and the indexes; the table-oid lock stays to commit. */
void tbl_close(table_t *table) {
  if (!table) {
    return;
  }
  close_rels(table);
  delete table;
}

/* The indexes of the table open now; see sm3.h. */
size_t tbl_indexes_open(const table_t *table) {
  return table->indexes.size() -
         std::count(table->indexes.begin(), table->indexes.end(), nullptr);
}

/* The definition the table was opened with. */
const table_def_t &tbl_def(const table_t *table) { return *table->def; }

/* The session the table was opened in. */
session_t *tbl_session(const table_t *table) { return table->session; }

/* An index's state as the handle has it; see sm3.h. */
index_state_t tbl_index_state(const table_t *table, uint64_t index) {
  for (size_t i = 0; i < table->def->indexes.size(); i++) {
    if (table->def->indexes[i].oid == index) {
      return table->states[i];
    }
  }
  return index_state_t::failed;
}

/* Whether the table's session may scan index now; see sm3.h. */
bool tbl_index_usable(const table_t *table, uint64_t index) {
  return index_usable(table->session, *table->def, index);
}

namespace {

/*
 * Insert the row of values and isnull, then its entry in every
 * index: a keyless row under a new _id, or under reserved if it is
 * not 0, as a rewrite keeps a row's; a keyed row with none, 0. id
 * is set on success.
 */
int insert_row(table_t *table, std::span<const sm2::datum_t> values,
               std::span<const bool> isnull, uint64_t reserved, uint64_t &id) {
  uint64_t r = reserved;
  std::string key;
  // A pointer the caller gave is fetched for the indexes that need
  // its value; the row stores a copy of its own.
  image_t row(vals_t{values, isnull});
  // Whether an entry goes in the row's own write.
  bool any = false;
  if (reserved == 0 && !table->def->column_store &&
      sm2::rel_chained(table->rel)) {
    for (size_t i = 0; i < table->indexes.size() && !any; i++) {
      any = entry_with_row(table, i);
    }
  }
  // Two references, which a std::function holds with no allocation.
  const sm2::row_entries_fn entries = [&](std::string_view row_key,
                                          std::vector<sm1::put_t> &puts) {
    for (size_t i = 0; i < table->indexes.size(); i++) {
      if (!entry_with_row(table, i)) {
        continue;
      }
      entry_t e;
      if (fetch_for(table, table->def->indexes[i], row) != 0 ||
          make_entry(table, i, row.row(), e) != 0) {
        return -1;
      }
      if (!e.belongs) {
        continue;
      }
      if (sm3::use_index(table, i) != 0) {
        return -1;
      }
      picked_t inc(row.row(), table->def->indexes[i].include_attnums);
      sm1::put_t put;
      if (sm2::idx_entry(table->indexes[i], e.d(), e.null(), row_key, inc.d(),
                         inc.null(), put) != 0) {
        return -1;
      }
      puts.push_back(std::move(put));
    }
    return 0;
  };
  if ((reserved == 0 ? sm2::rel_insert(table->rel, values, isnull, r, &key,
                                       any ? &entries : nullptr)
                     : sm2::rel_insert_at(table->rel, reserved, values, isnull,
                                          &key)) != 0) {
    return row_failed(table);
  }
  for (size_t i = 0; i < table->indexes.size(); i++) {
    if (!maintained(table, i) || (any && entry_with_row(table, i))) {
      continue;
    }
    entry_t e;
    if (fetch_for(table, table->def->indexes[i], row) != 0 ||
        make_entry(table, i, row.row(), e) != 0 ||
        (e.belongs && add_entry(table, i, e, row.row(), key) != 0)) {
      return -1;
    }
  }
  id = r;
  return 0;
}

/*
 * The key of a keyless table's row with _id id, its _id encoded
 * (../ROWSTORE.md §2.1), into key; a table with a primary key names its
 * row by the key's values, not by _id: SM_ERR_INVALID.
 */
int id_key(table_t *t, uint64_t id, std::string &key) {
  if (sm2::rel_keyed(t->rel)) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "table: " + t->def->name +
                           " has a primary key; name its row by its key");
  }
  key = sm2::id_key(id);
  return 0;
}

} // namespace

/* Insert the row, then its entry in every index; see sm3.h. */
int tbl_insert(table_t *table, std::span<const sm2::datum_t> values,
               std::span<const bool> isnull, uint64_t &id) {
  resolved_t resolved;
  if (need_writable(table) != 0 || need_not_null(table, isnull) != 0 ||
      resolve_annex(table, values, isnull, resolved) != 0 ||
      insert_row(table, values, isnull, 0, id) != 0) {
    return -1;
  }
  // A column store table's delta grows toward its seal (§10.4),
  // counted at the commit.
  if (table->def->column_store) {
    return count_delta(table, values, isnull);
  }
  return 0;
}

/*
 * The row that has entry e's key in unique index i of t now, past
 * the snapshot, its _id in found, and with tuple its newest
 * version's tuple there: 0, 1 if none has, or -1. READ COMMITTED
 * alone has such a read.
 * 1. Set a savepoint.
 * 2. Find the row by the key's newest version. sm1 reads a newest
 *    version only under a lock on the key.
 * 3. With tuple, lock the row shared and read its newest version.
 * 4. Roll back to the savepoint, which gives the locks back at once.
 *    The caller is left holding nothing of the key, or it would
 *    stand between the row's owner and the row.
 */
int find_now(sm3::table_t *t, size_t i, const entry_t &e, uint64_t &found,
             std::string *tuple) {
  int mark = sm3::savepoint(t->session);
  if (mark < 0) {
    return -1;
  }
  std::string row;
  int rc =
      t->def->indexes[i].tree
          ? tree_find(t, i, e, true, found, row)
          : sm2::idx_find_latest(t->indexes[i], e.d(), e.null(), found, &row);
  // The row's newest version too, under a lock on it, which the
  // rollback gives back with the entry's; gone since, it is none.
  std::string_view v;
  if (0 == rc && nullptr != tuple &&
      (0 != sm2::rel_lock(t->rel, row, sm1::SM_LOCKMODE_SH) ||
       (rc = sm2::rel_read_latest(t->rel, row, v)) < 0)) {
    rc = -1;
  }
  if (0 == rc && nullptr != tuple) {
    tuple->assign(v);
  }
  // Release the locks and the internal mark. A failed lookup leaves
  // its transaction for the caller to abort, as other row calls do.
  if (rc < 0 || sm3::rollback(t->session, mark) != 0 ||
      sm3::forget(t->session, mark) != 0) {
    return -1;
  }
  return rc;
}

/* Insert the row unless an arbiter index has its key; see sm3.h. */
int tbl_insert_arbiter(table_t *table, std::span<const sm2::datum_t> values,
                       std::span<const bool> isnull,
                       std::span<const uint64_t> arbiters, uint64_t &id,
                       std::string *tuple) {
  resolved_t resolved;
  if (need_writable(table) != 0 || need_not_null(table, isnull) != 0 ||
      resolve_annex(table, values, isnull, resolved) != 0) {
    return -1;
  }
  const table_def_t &def = *table->def;
  // Each arbiter must be a unique index of the table.
  for (uint64_t oid : arbiters) {
    bool found = false;
    for (const index_def_t &x : def.indexes) {
      found = found || (x.oid == oid && x.unique);
    }
    if (!found) {
      return sm1::seterr(sm1::SM_ERR_INVALID, "insert: " + std::to_string(oid) +
                                                  " is not a unique index of " +
                                                  def.name);
    }
  }
  image_t row(vals_t{values, isnull});
  // The arbiters, each with the row's entry in it, if it has one;
  // the primary key among them is the row itself, written last.
  std::vector<size_t> arb;
  std::vector<entry_t> entry(table->indexes.size());
  size_t primary = SIZE_MAX;
  for (size_t i = 0; i < table->indexes.size(); i++) {
    const index_def_t &x = def.indexes[i];
    bool arbiter = x.unique && (arbiters.empty() ||
                                std::find(arbiters.begin(), arbiters.end(),
                                          x.oid) != arbiters.end());
    if (!arbiter || (!x.primary && table->states[i] == index_state_t::failed)) {
      continue;
    }
    if (use_index(table, i) != 0 || fetch_for(table, x, row) != 0 ||
        make_entry(table, i, row.row(), entry[i]) != 0) {
      return -1;
    }
    if (x.primary) {
      primary = i;
    } else if (entry[i].belongs) {
      // A row a partial index does not take has no key in it.
      arb.push_back(i);
    }
  }
  std::vector<size_t> looked = arb;
  if (primary != SIZE_MAX) {
    looked.push_back(primary);
  }
  const bool rc_level =
      table->session->level == sm1::xctlevel_t::read_committed;
look:
  // Look first, locking nothing: a row with the key that the
  // snapshot shows is the conflict. At READ COMMITTED the snapshot
  // may be behind, and show a row deleted since, which a caller
  // that came back for it would be shown for ever: there the row
  // is confirmed against the newest version.
  for (size_t i : looked) {
    uint64_t found = 0;
    std::string row;
    int rc = def.indexes[i].tree
                 ? tree_find(table, i, entry[i], false, found, row)
                 : sm2::idx_find(table->indexes[i], entry[i].d(),
                                 entry[i].null(), found, &row);
    if (0 == rc && rc_level) {
      rc = find_now(table, i, entry[i], found, tuple);
    } else if (0 == rc && nullptr != tuple) {
      // The row as the snapshot that showed its entry shows it.
      std::string_view v;
      rc = sm2::rel_read(table->rel, row, v);
      tuple->assign(v);
    }
    if (rc < 0) {
      return -1;
    }
    if (rc == 0) {
      id = found;
      return 1;
    }
  }
  // None seen, but one may have been put there since the
  // snapshot, or be on its way. So the arbiters' entries go in
  // before the row: sm1's insert waits for a transaction that has
  // not ended, and says at once if a row is there, when nothing
  // but these entries has been written. The row, under its key,
  // is the primary key's entry, and comes last of them.
  // A keyless row's key is its _id, drawn now; a keyed row has none.
  uint64_t r = 0;
  std::string key;
  if ((!sm2::rel_keyed(table->rel) && sm2::rel_reserve(table->rel, r) != 0) ||
      sm2::rel_row_key(table->rel, r, values, isnull, key) != 0) {
    return -1;
  }
  // A tree's entry goes in after its row, never before:
  // another's check would find it
  // naming no row, and call it dead. So a tree arbiter's is added
  // last.
  std::vector<size_t> trees;
  for (auto it = arb.begin(); it != arb.end();) {
    if (def.indexes[*it].tree) {
      trees.push_back(*it);
      it = arb.erase(it);
    } else {
      ++it;
    }
  }
  // The savepoint that what is written is taken back to, if a later key
  // turns out another's. An erase would not do: the running statement may
  // not change a row twice, and the key would stay held to the end of the
  // transaction. A lone entry, or row, that fails has written nothing.
  int mark = 0;
  if ((!trees.empty() || arb.size() + (primary != SIZE_MAX) > 1) &&
      (mark = sm3::savepoint(table->session)) < 0) {
    return -1;
  }
  for (size_t n = 0; n <= arb.size(); n++) {
    size_t i = n < arb.size() ? arb[n] : primary;
    int rc = n < arb.size() ? add_entry(table, i, entry[i], row.row(), key)
             : r != 0       ? sm2::rel_insert_at(table->rel, r, values, isnull)
                            : sm2::rel_insert(table->rel, values, isnull, r);
    if (rc == 0) {
      continue;
    }
    if (sm1::errnum() != sm1::SM_ERR_DUPKEY || i == SIZE_MAX) {
      return n < arb.size() ? -1 : row_failed(table);
    }
    // The key is a row's that the snapshot did not show: take
    // back the entries put in so far, and say which row has it.
    uint64_t found = 0;
    if (0 != mark && (0 != sm3::rollback(table->session, mark) ||
                      0 != sm3::forget(table->session, mark))) {
      return -1;
    }
    rc = find_now(table, i, entry[i], found, tuple);
    if (rc < 0) {
      return -1;
    }
    if (rc == 1) {
      // Gone again already, deleted and committed: look once more.
      arb.insert(arb.end(), trees.begin(), trees.end());
      goto look;
    }
    id = found;
    return 1;
  }
  // The tree arbiters' entries, the row written: a key another's
  // takes the row back, and says which row has it.
  for (size_t i : trees) {
    if (add_entry(table, i, entry[i], row.row(), key) == 0) {
      continue;
    }
    if (sm1::errnum() != sm1::SM_ERR_DUPKEY) {
      return -1;
    }
    if (0 != sm3::rollback(table->session, mark) ||
        0 != sm3::forget(table->session, mark)) {
      return -1;
    }
    uint64_t found = 0;
    int rc = find_now(table, i, entry[i], found, tuple);
    if (rc < 0) {
      return -1;
    }
    if (rc == 1) {
      arb.insert(arb.end(), trees.begin(), trees.end());
      goto look;
    }
    id = found;
    return 1;
  }
  if (0 != mark && 0 != sm3::forget(table->session, mark)) {
    return -1;
  }
  // Its entries in the indexes that are no arbiter: a duplicate in
  // one of those is an error, as in tbl_insert. A tree arbiter's is in
  // already, above.
  for (size_t i = 0; i < table->indexes.size(); i++) {
    if (!maintained(table, i) ||
        std::find(arb.begin(), arb.end(), i) != arb.end() ||
        std::find(trees.begin(), trees.end(), i) != trees.end()) {
      continue;
    }
    entry_t e;
    if (fetch_for(table, def.indexes[i], row) != 0 ||
        make_entry(table, i, row.row(), e) != 0 ||
        (e.belongs && add_entry(table, i, e, row.row(), key) != 0)) {
      return -1;
    }
  }
  id = r;
  // The row is in: the delta grows toward its seal, as an insert's does
  // (§10.4). A row found, which returned above, adds nothing.
  if (def.column_store) {
    return count_delta(table, values, isnull);
  }
  return 0;
}

/*
 * A column store table's write of a row its delta store does not hold;
 * defined below, with the reads.
 */
static int col_write(sm3::table_t *table, uint64_t id,
                     const std::function<int()> &write,
                     const std::span<const sm2::datum_t> *values,
                     std::span<const bool> isnull, sm3::pin_ref_t *ref,
                     std::string_view *old);

/*
 * tbl_update, with ref and old both given or both null: with them,
 * the old row is pinned into ref, and old views it.
 */
static int update_row(table_t *table, uint64_t id, std::string_view key,
                      std::span<const sm2::datum_t> values,
                      std::span<const bool> isnull, pin_ref_t *ref,
                      std::string_view *old) {
  // No old row until the write succeeds.
  if (old) {
    *old = {};
  }
  resolved_t resolved;
  if (need_writable(table) != 0 || need_not_null(table, isnull) != 0 ||
      resolve_annex(table, values, isnull, resolved) != 0) {
    return -1;
  }
  // The old row is pinned, in a pin of this call's, so the index
  // calls below leave it where it is; and its datums out of line
  // are held until its index entries are found and removed. The
  // pin goes to ref only once all of it succeeds, as values may
  // point into the row ref holds.
  pin_t *p = pin_take(table->session);
  bool kept = false;
  defer {
    if (!kept) {
      pin_put(p);
    }
  };
  // A row whose primary key changes moves, and every entry of it,
  // naming it by its key, moves with it (../CLUSTER.md §4). A row
  // a concurrent transaction moved is SM_ERR_MOVED, not followed
  // (../ROWSTORE.md §2.5).
  std::string_view image;
  std::string at;
  if (0 != sm2::rel_update(table->rel, key, id, values, isnull, p->raw, image,
                           true, &at)) {
    return row_failed(table);
  }
  // What the old row held out of line is forgotten, not erased, if a
  // step below fails: the caller rolls back, and the old row is live.
  bool released = false;
  defer {
    if (!released) {
      sm2::rel_forget(table->rel);
    }
  };
  const bool moved = at != key;
  const table_def_t &def = *table->def;
  deformed_t before(def.schema.size());
  if (!table->indexes.empty() &&
      sm2::tup_deform(def.desc, image, before.d,
                      {before.null.get(), before.n}) != 0) {
    return -1;
  }
  vals_t after{values, isnull};
  image_t was_row(table->indexes.empty() ? vals_t{} : before.row());
  image_t is_row(after);
  for (size_t i = 0; i < table->indexes.size(); i++) {
    if (!maintained(table, i)) {
      continue;
    }
    const index_def_t &x = def.indexes[i];
    // No column the index depends on changed: leave it alone,
    // and the evaluator unasked.
    int same = moved ? 0 : unchanged(def, x, before.row(), after);
    if (same < 0) {
      return -1;
    }
    if (same) {
      continue;
    }
    entry_t was, is;
    if (fetch_for(table, x, was_row) != 0 || fetch_for(table, x, is_row) != 0 ||
        make_entry(table, i, was_row.row(), was) != 0 ||
        make_entry(table, i, is_row.row(), is) != 0) {
      return -1;
    }
    // A column it reads changed, yet the entry may not have: the
    // row is in the index both times, under an equal key, with
    // the same INCLUDE columns.
    if (!moved && !x.eval.empty() && was.belongs && is.belongs) {
      int kept = keys_equal(x, was, is);
      if (kept == 1) {
        kept = cols_same(def, x.include_attnums, was_row.row(), is_row.row(),
                         false);
      }
      if (kept < 0) {
        return -1;
      }
      if (kept) {
        continue;
      }
    }
    if ((was.belongs && remove_entry(table, i, was, key) != 0) ||
        (is.belongs && add_entry(table, i, is, is_row.row(), at) != 0)) {
      return -1;
    }
  }
  // The indexes are fixed: what the old row held out of line goes.
  released = true;
  if (sm2::rel_release(table->rel) != 0) {
    return -1;
  }
  if (ref) {
    unpin(*ref);
    pin_hold(p, table->def, image, *ref);
    kept = true;
    *old = image;
  }
  return 0;
}

/* Replace the row, then fix each index it changed; see sm3.h. */
int tbl_update(table_t *table, uint64_t id,
               std::span<const sm2::datum_t> values,
               std::span<const bool> isnull) {
  std::string key;
  return 0 != id_key(table, id, key)
             ? -1
             : col_write(
                   table, id,
                   [&] {
                     return update_row(table, id, key, values, isnull, nullptr,
                                       nullptr);
                   },
                   &values, isnull, nullptr, nullptr);
}

/* As above, pinning the row replaced into ref; see sm3.h. */
int tbl_update(table_t *table, uint64_t id,
               std::span<const sm2::datum_t> values,
               std::span<const bool> isnull, pin_ref_t &ref,
               std::string_view &old) {
  std::string key;
  return 0 != id_key(table, id, key)
             ? -1
             : col_write(
                   table, id,
                   [&] {
                     return update_row(table, id, key, values, isnull, &ref,
                                       &old);
                   },
                   &values, isnull, &ref, &old);
}

/*
 * tbl_delete, with ref and old both given or both null: with them,
 * the row deleted is pinned into ref, and old views it.
 */
static int delete_row(table_t *table, std::string_view key, pin_ref_t *ref,
                      std::string_view *old) {
  // No old row until the write succeeds.
  if (old) {
    *old = {};
  }
  if (need_writable(table) != 0) {
    return -1;
  }
  // The row is pinned, in a pin of this call's, so the index calls
  // below leave it where it is; and its datums out of line are
  // held until its index entries are found and removed. The pin
  // goes to ref only once all of it succeeds.
  pin_t *p = pin_take(table->session);
  bool kept = false;
  defer {
    if (!kept) {
      pin_put(p);
    }
  };
  std::string_view image;
  if (0 != sm2::rel_delete(table->rel, key, p->raw, image, true)) {
    return -1;
  }
  // As an update's: forgotten, not erased, if a step below fails.
  bool released = false;
  defer {
    if (!released) {
      sm2::rel_forget(table->rel);
    }
  };
  const table_def_t &def = *table->def;
  deformed_t before(def.schema.size());
  if (!table->indexes.empty() &&
      sm2::tup_deform(def.desc, image, before.d,
                      {before.null.get(), before.n}) != 0) {
    return -1;
  }
  image_t was_row(table->indexes.empty() ? vals_t{} : before.row());
  for (size_t i = 0; i < table->indexes.size(); i++) {
    if (!maintained(table, i)) {
      continue;
    }
    entry_t was;
    if (fetch_for(table, def.indexes[i], was_row) != 0 ||
        make_entry(table, i, was_row.row(), was) != 0 ||
        (was.belongs && remove_entry(table, i, was, key) != 0)) {
      return -1;
    }
  }
  // The indexes are fixed: what the row held out of line goes.
  released = true;
  if (sm2::rel_release(table->rel) != 0) {
    return -1;
  }
  if (ref) {
    unpin(*ref);
    pin_hold(p, table->def, image, *ref);
    kept = true;
    *old = image;
  }
  return 0;
}

/* Delete the row, then its entry in every index; see sm3.h. */
int tbl_delete(table_t *table, uint64_t id) {
  std::string key;
  return 0 != id_key(table, id, key)
             ? -1
             : col_write(
                   table, id,
                   [&] { return delete_row(table, key, nullptr, nullptr); },
                   nullptr, {}, nullptr, nullptr);
}

/* As above, pinning the row deleted into ref; see sm3.h. */
int tbl_delete(table_t *table, uint64_t id, pin_ref_t &ref,
               std::string_view &old) {
  std::string key;
  return 0 != id_key(table, id, key)
             ? -1
             : col_write(
                   table, id,
                   [&] { return delete_row(table, key, &ref, &old); }, nullptr,
                   {}, &ref, &old);
}

/* Begin a bulk load into the table; see sm3.h. */
int tbl_load_open(table_t *table, loader_t *&out) {
  if (need_writable(table) != 0) {
    return -1;
  }
  sm1::session_t *s = table->session->sm1;
  uint64_t storeid = table->def->storeid;
  std::unique_ptr<loader_t> l(new loader_t);
  l->table = table;
  // A column store table's load writes row groups, in a table with
  // rows too: a new row group conflicts with no key (../COLSTORE.md
  // §9.2).
  if (table->def->column_store) {
    l->rg.reset(new rg_build_t);
    rg_build_begin(*l->rg, table);
    out = l.release();
    return 0;
  }
  // Only an empty table is loaded from files. Look before
  // locking, so that a load into a table with rows keeps no one
  // out.
  bool empty;
  if (sm1::store_empty(s, storeid, empty) != 0) {
    return -1;
  }
  // A temporary table is its session's alone: no one to keep out.
  if (empty && !table->exclusive && table->def->nspoid != nsp_temp) {
    // Keep every other transaction out, readers too, to the end of
    // this one: sm1's loader checks nothing against the store, and
    // waits for no one (BULKLOAD.md §3.1). The lock is taken only
    // if it is free now. A load does not wait for it: the rows can
    // be inserted instead, and waiting here, with the table's lock
    // already held to write, is how two loads would deadlock.
    int held = lock_table_now(s, table->def->oid, sm1::SM_LOCKMODE_EX);
    if (held < 0) {
      return -1;
    }
    if (held == 1) {
      empty = false;
    } else {
      table->exclusive = true;
      // A writer may have put a row in before the lock was taken.
      if (sm1::store_empty(s, storeid, empty) != 0) {
        return -1;
      }
    }
  }
  if (empty) {
    // A table keyed by a primary key gets its rows in no order; a
    // keyless one in its _ids' (../CLUSTER.md §5).
    bool keyed = sm2::rel_keyed(table->rel);
    // A chained table's rows are its store's chained keys.
    if (sm1::load_open(s, storeid, l->load) != 0 ||
        sm1::load_stream(l->load, !keyed, l->heap,
                         sm2::rel_chained(table->rel)) != 0) {
      return -1;
    }
    // An index's entries arrive in the heap's order, not its own. A
    // tree's are sorted for it, and it is built whole at the close
    // (../BTREELOAD_PLAN.md).
    l->streams.resize(table->indexes.size());
    l->pages.assign(table->indexes.size(), no_pages);
    for (size_t i = 0; i < l->streams.size(); i++) {
      if (table->def->indexes[i].tree && maintained(table, i)) {
        if (use_index(table, i) != 0 ||
            sm2::idx_load_tree(table->indexes[i], l->load, l->streams[i],
                               l->pages[i]) != 0) {
          return -1;
        }
      } else if (sm1::load_stream(l->load, false, l->streams[i]) != 0) {
        return -1;
      }
    }
  }
  out = l.release();
  return 0;
}

/*
 * Put what load l holds into its table, and end sm1's load:
 * 1. Build each tree from its sorted entries, its pages to the load.
 * 2. Close the load: the rows, the entries and the pages go into the
 *    store at once.
 * 3. Write each tree's page 0, which names pages now in the store.
 * A build that fails cancels the load, as a close that fails ends it.
 */
static int finish_load(loader_t *l) {
  table_t *table = l->table;
  sm1::loader_t *load = l->load;
  l->load = nullptr;
  for (size_t i = 0; i < l->pages.size(); i++) {
    if (l->pages[i] != no_pages &&
        sm2::idx_load_build(table->indexes[i], load, l->streams[i],
                            l->pages[i]) != 0) {
      // Which index has the key: a unique tree's duplicate is found
      // as its entries are sorted, here.
      if (sm1::errnum() == sm1::SM_ERR_DUPKEY) {
        sm1::setdup({table->def->indexes[i].oid, {}});
      }
      sm1::load_cancel(load);
      return -1;
    }
  }
  if (sm1::load_close(load) != 0) {
    return -1;
  }
  for (size_t i = 0; i < l->pages.size(); i++) {
    if (l->pages[i] != no_pages && sm2::idx_load_root(table->indexes[i]) != 0) {
      return -1;
    }
  }
  return 0;
}

/* Hand a row to a bulk load; see sm3.h. */
int tbl_load_add(loader_t *l, std::span<const sm2::datum_t> values,
                 std::span<const bool> isnull, uint64_t &id) {
  table_t *table = l->table;
  if (l->rg) {
    if (sm_should_stop()) {
      return sm1::seterr(sm1::SM_ERR_INTERRUPTED, "load: interrupted");
    }
    if (need_not_null(table, isnull) != 0) {
      return -1;
    }
    // The row's _id now, from the table's sequence; it keeps it in
    // its row group.
    uint64_t r = 0;
    if (sm2::rel_reserve(table->rel, r) != 0 ||
        rg_build_add(*l->rg, r, values, isnull) != 0) {
      return -1;
    }
    if (rg_build_full(*l->rg) && rg_build_flush(*l->rg) != 0) {
      return -1;
    }
    id = r;
    return 0;
  }
  if (l->load == nullptr) {
    return tbl_insert(table, values, isnull, id);
  }
  // Once, before the row goes in: its streams stop for no interrupt
  // (sm1::load_stream), so a failure leaves nothing to undo, and the
  // caller may hand the row again.
  if (sm_should_stop()) {
    return sm1::seterr(sm1::SM_ERR_INTERRUPTED, "load: interrupted");
  }
  if (need_not_null(table, isnull) != 0) {
    return -1;
  }
  uint64_t r = 0;
  std::string key;
  int rc = sm2::rel_load(table->rel, l->load, l->heap, values, isnull, r, &key);
  if (rc < 0) {
    return -1;
  }
  if (rc == 1) {
    // A row a load does not take, too long or to be stored out of
    // line: what is loaded so far goes into the table, and this
    // row and those after it are inserted.
    return finish_load(l) != 0 ? -1 : tbl_insert(table, values, isnull, id);
  }
  // Its entry in every index, as tbl_insert makes it. No value is
  // out of line: rel_load took the row.
  vals_t row{values, isnull};
  for (size_t i = 0; i < table->indexes.size(); i++) {
    if (!maintained(table, i)) {
      continue;
    }
    entry_t e;
    if (use_index(table, i) != 0 || make_entry(table, i, row, e) != 0) {
      return -1;
    }
    if (!e.belongs) {
      continue;
    }
    picked_t inc(row, table->def->indexes[i].include_attnums);
    if (sm2::idx_load(table->indexes[i], l->load, l->streams[i], e.d(),
                      e.null(), key, inc.d(), inc.null()) != 0) {
      // Which index has the key, when it is found now, not at the
      // close.
      if (sm1::errnum() == sm1::SM_ERR_DUPKEY) {
        sm1::setdup({table->def->indexes[i].oid, {}});
      }
      return -1;
    }
  }
  id = r;
  return 0;
}

/* Finish a bulk load; see sm3.h. */
int tbl_load_close(loader_t *l) {
  std::unique_ptr<loader_t> own(l);
  // The rows past the last row group go into the delta store, under
  // their _ids, for a later seal (../COLSTORE.md §9.2).
  if (l->rg) {
    col_delta_t &d = counts_here(l->table->session).inserts[l->table->def->oid];
    d.rows += l->rg->ids.size();
    d.bytes += l->rg->bytes;
    d.total += l->rg->bytes + l->rg->annexed;
    return rg_build_to_delta(*l->rg,
                             [&](uint64_t id, std::span<const sm2::datum_t> v,
                                 std::span<const bool> n) {
                               uint64_t got;
                               return insert_row(l->table, v, n, id, got);
                             });
  }
  return l->load == nullptr ? 0 : finish_load(l);
}

/* Free a bulk load's handle, and no more; see sm3.h. */
void tbl_load_free(loader_t *l) { delete l; }

/* Read a datum out of line; see sm3.h. */
int tbl_fetch(table_t *table, std::string_view ptr, std::string &out) {
  sm2::annex_ptr_t p;
  if (sm2::parse_annex_ptr(ptr, p)) {
    return sm2::annex_fetch(table->session->sm1, p, out);
  }
  return sm2::toast_fetch(table->rel, ptr, out);
}

/* Fetch a row's columns that are out of line; see internal.h. */
int tbl_fetch_cols(table_t *table, const std::vector<int32_t> &atts,
                   std::span<sm2::datum_t> row, std::span<const bool> isnull,
                   std::vector<std::string> &own) {
  image_t image(vals_t{row, isnull});
  if (fetch_cols(table, image, atts) != 0) {
    return -1;
  }
  // The values go to the caller, and the datums with them: a
  // string's bytes stay where they are when it is moved.
  std::copy(image.d.begin(), image.d.end(), row.begin());
  for (std::string &v : image.own) {
    own.push_back(std::move(v));
  }
  return 0;
}

/*
 * Copy a column store table's row with _id id from the row group that
 * holds it live (../COLSTORE.md §8), as the transaction sees it, or
 * newest committed with latest, into out: 1 if none does.
 */
static int col_read(table_t *table, uint64_t id, bool latest, row_copy_t &out) {
  sm1::session_t *s = table->session->sm1;
  bool was = false;
  if (latest && sm1::view_latest(s, true, &was) != 0) {
    return -1;
  }
  place_t place;
  int rc = col_lookup(table, id, place, &out);
  if (latest) {
    sm1::view_latest(s, was);
  }
  return rc;
}

/*
 * Whether a column store table's read of the delta store that gave rc
 * is to be read again from the row groups: the delta store has no
 * version of the row (1), or, read newest, the seal's tombstone
 * (SM_ERR_SEALED, which sm1::read_latest gives for a row a move took
 * elsewhere). The error is then cleared.
 */
static bool col_elsewhere(const table_t *table, int rc) {
  if (!table->def->column_store) {
    return false;
  }
  if (rc == -1 && sm1::errnum() == sm1::SM_ERR_SEALED) {
    sm1::reseterr();
    return true;
  }
  return rc == 1;
}

/*
 * A read of row id whose read of the delta store gave rc: in a column
 * store table, a row the delta store has no version of, or the seal's
 * tombstone of (col_elsewhere), is read from its row group, and its
 * tuple held in the table until the next such read. rc for any other
 * table.
 */
static int col_reread(table_t *table, uint64_t id, bool latest, int rc,
                      std::string_view &tuple) {
  if (!col_elsewhere(table, rc)) {
    return rc;
  }
  tuple = {};
  row_copy_t row;
  rc = col_read(table, id, latest, row);
  if (rc != 0) {
    return rc;
  }
  if (sm2::tup_encode(
          table->def->desc, row.values,
          std::span<const bool>(row.isnull.get(), row.values.size()),
          table->col_row) != 0) {
    return -1;
  }
  tuple = table->col_row;
  return 0;
}

/* Read the row with _id id; see sm3.h. */
int tbl_read(table_t *table, uint64_t id, std::string_view &tuple) {
  std::string key;
  tuple = {};
  return 0 != id_key(table, id, key)
             ? -1
             : col_reread(table, id, false,
                          sm2::rel_read(table->rel, key, tuple), tuple);
}

/* Read the newest committed version of the row with _id id. */
int tbl_read_latest(table_t *table, uint64_t id, std::string_view &tuple) {
  std::string key;
  tuple = {};
  return 0 != id_key(table, id, key)
             ? -1
             : col_reread(table, id, true,
                          sm2::rel_read_latest(table->rel, key, tuple), tuple);
}

/*
 * Read the row with _id id into a pin, by read, sm2::rel_read or
 * sm2::rel_read_latest at a key, pointing ref at it; ref's pin is
 * released first, and on 1 or -1 ref names none.
 */
template <typename F>
static int read_into(table_t *table, pin_ref_t &ref, std::string_view &tuple,
                     F read) {
  tuple = {};
  // A read into ref replaces the row it held, in the same pin when
  // there is one, whose iterator sm1 may seek again.
  pin_t *p = pin_reread(ref);
  if (!p) {
    p = pin_take(table->session);
  }
  int rc = read(p->raw);
  if (rc != 0) {
    pin_put(p);
    tuple = {};
    return rc;
  }
  pin_hold(p, table->def, tuple, ref);
  return 0;
}

/*
 * As col_reread, into a pin, pointing ref at it. The pin holds a row group's
 * row as datums, and tuple is empty.
 */
static int col_reread(table_t *table, uint64_t id, bool latest, int rc,
                      pin_ref_t &ref, std::string_view &tuple) {
  if (!col_elsewhere(table, rc)) {
    return rc;
  }
  pin_t *p = pin_reread(ref);
  if (!p) {
    p = pin_take(table->session);
  }
  tuple = {};
  rc = col_read(table, id, latest, p->held);
  if (rc != 0) {
    pin_put(p);
    return rc;
  }
  pin_hold_copy(p, table->def, ref);
  return 0;
}

static int row_gone(table_t *table, uint64_t id);

/*
 * Whether the transaction's view sees row id of a column store table,
 * in the delta store or in a row group: 1, 0, or -1.
 */
static int col_seen(table_t *table, uint64_t id) {
  std::string_view tuple;
  int r = sm2::rel_read(table->rel, sm2::id_key(id), tuple);
  if (r <= 0) {
    return r < 0 ? -1 : 1;
  }
  place_t place;
  r = col_find_seen(table, id, place);
  return r < 0 ? -1 : r == 0 ? 1 : 0;
}

/*
 * Take X on row group rg_id, held to the commit: its other writers wait,
 * and its compaction and its elimination give up. 0 or -1.
 */
static int lock_rg(table_t *table, uint64_t rg_id) {
  return sm1::lock_row(table->session->sm1, table->def->storeid,
                       rg_lock_key(rg_id), sm1::SM_LOCKMODE_EX, false,
                       rglock_relid);
}

/*
 * Hide row id, just written at another place than written, from the
 * transaction's own reads of the version its snapshot sees, by a bit of
 * that version's deletes entry (../COLSTORE.md §9): for a writer older
 * than the RG compaction or the elimination that moved the row. A row the
 * snapshot sees in no row group, or at written, whose bit the
 * running statement does not see yet, needs none.
 */
static int hide_seen(table_t *table, uint64_t id, place_t written = {}) {
  place_t seen;
  int f = col_find_seen(table, id, seen);
  if (f != 0) {
    return f < 0 ? -1 : 0;
  }
  if (seen == written) {
    return 0;
  }
  // The row group's lock guards every version's entry.
  rg_deletes_t *d = nullptr;
  if (lock_rg(table, seen.rg_id) != 0 ||
      col_hold_deletes(table, seen.rg_id, seen.ver, d) != 0) {
    return -1;
  }
  return col_bit(d->own, seen.rno)
             ? 0
             : col_put_delete(table->session, *d, seen.rno);
}

/*
 * Hide row id, deleted in its row group, from the transaction's own
 * reads of the delta store, when its snapshot is older than the seal
 * that took the row there (../COLSTORE.md §9): its snapshot reads the
 * delta row, live. A tombstone of its own over the seal's then hides
 * it; a snapshot that sees the seal needs none.
 */
static int hide_sealed(table_t *table, uint64_t id) {
  std::string key = sm2::id_key(id);
  std::string_view tuple;
  int r = sm2::rel_read(table->rel, key, tuple);
  if (r != 0) {
    return r < 0 ? -1 : 0;
  }
  return sm2::rel_hide_sealed(table->rel, key);
}

/*
 * Whether row id of a column store table is live at the newest state
 * in its delta store, under its exclusive lock, taken here and held:
 * a row that a move of sm's own, an elimination, put back there after
 * a write found it elsewhere. The lock keeps any later move from it.
 * 1, 0, or -1.
 */
static int moved_back(table_t *table, uint64_t id) {
  std::string key = sm2::id_key(id);
  // The row's lock, as a write of it takes: an elimination in flight
  // that holds it is waited for.
  if (sm2::rel_lock(table->rel, key, sm1::SM_LOCKMODE_EX, false) != 0) {
    return -1;
  }
  sm1::session_t *s = table->session->sm1;
  bool was = false;
  if (sm1::view_latest(s, true, &was) != 0) {
    return -1;
  }
  std::string_view tuple;
  int r = sm2::rel_read(table->rel, key, tuple);
  sm1::view_latest(s, was);
  return r < 0 ? -1 : r == 0 ? 1 : 0;
}

/* A test's hook into col_write; see colstore.h. */
std::function<void()> col_write_hook;

/* A test's hook into col_write, past the lookup; see colstore.h. */
std::function<void()> col_found_hook;

/* A test's hook between a scan's two opens; see colstore.h. */
std::function<void()> col_open_hook;

/* A test's hook into col_meta_seen; see colstore.h. */
std::function<void()> col_meta_hook;

/*
 * A write of row id by write in the delta store: in a column store
 * table, a row the delta store has no version of (SM_ERR_NOTFOUND),
 * or a seal's tombstone of (SM_ERR_SEALED), is written in its row
 * group (../COLSTORE.md §8). write's result for any other table or
 * error. values is null for a delete.
 * 1. A write in the delta store over a moved-in version that the
 *    snapshot does not see: the snapshot sees the row in a row group,
 * where a bit of its old version hides it.
 * 2. Find the row group of its newest committed copy, take the row
 *    group's lock and then the row's, and find it again if it is no
 *    longer there. The locks keep an elimination from moving the row,
 *    so the place, and the row read there, stay (ISSUE.md 1.7). None: the row
 * may have moved into the delta store before, by an elimination; then write it
 * there again. Else, of a row the transaction sees, it was changed since.
 * 3. With ref, read the row as it is, before it is written.
 * 4. Delete it there by its bit; an update puts values into the
 *    delta store as its new version.
 * 5. The snapshot sees the row at an older place: a bit there too.
 *    A delete whose snapshot sees the row in the delta store, older
 *    than the seal that took it: a tombstone of its own there.
 * 6. With ref, pin the row read into ref, as datums: old is empty.
 */
static int col_write(table_t *table, uint64_t id,
                     const std::function<int()> &write,
                     const std::span<const sm2::datum_t> *values,
                     std::span<const bool> isnull, pin_ref_t *ref,
                     std::string_view *old) {
  int rc = write();
  if (!table->def->column_store) {
    return rc;
  }
  place_t place;
  bool sealed = false;
  for (int tries = 0;; tries++) {
    // 1. Over a moved-in version: told once, and asked after every
    //    write, so a failed one leaves nothing for the next.
    const bool over = sm1::wrote_over_moved_in(table->session->sm1);
    if (rc == 0) {
      return over ? hide_seen(table, id) : 0;
    }
    if (sm1::errnum() != sm1::SM_ERR_NOTFOUND &&
        sm1::errnum() != sm1::SM_ERR_SEALED) {
      return rc;
    }
    sealed = sm1::errnum() == sm1::SM_ERR_SEALED;
    if (col_write_hook) {
      col_write_hook();
    }
    // 2. Its place in a row group, under the row group's lock and its
    //    own, in the order of mark_deleted(): an elimination in flight
    //    that holds them is waited for.
    std::string key;
    if (id_key(table, id, key) != 0) {
      return -1;
    }
    int f = 0;
    for (bool locked = false;; locked = true) {
      f = col_find_latest(table, id, place);
      if (f < 0) {
        return -1;
      }
      if (f == 1 && locked) {
        break;
      }
      if ((f == 0 && lock_rg(table, place.rg_id) != 0) ||
          sm2::rel_lock(table->rel, key, sm1::SM_LOCKMODE_EX, false) != 0) {
        return -1;
      }
      // Moved or deleted while a lock was waited for: found again.
      int at = f == 0 ? col_live_at(table, place) : 0;
      if (at < 0) {
        return -1;
      }
      if (at == 1) {
        break;
      }
    }
    if (f == 0) {
      if (col_found_hook) {
        col_found_hook();
      }
      break;
    }
    // None: moved back into the delta store meanwhile, written there
    // again, as the lock now keeps it there.
    int back = moved_back(table, id);
    if (back < 0) {
      return -1;
    }
    if (back == 1 && tries < 2) {
      rc = write();
      continue;
    }
    // Gone from the newest state: above read committed, a row the
    // view sees was changed since; at read committed, there is none
    // to write.
    int seen = col_seen(table, id);
    if (seen < 0) {
      return -1;
    }
    return seen == 1 && table->session->level != sm1::xctlevel_t::read_committed
               ? row_gone(table, id)
               : sm1::seterr(sm1::SM_ERR_NOTFOUND,
                             "column store: no row " + std::to_string(id));
  }
  // 3. The row as it is, in a pin that goes to ref once it is written.
  pin_t *was = nullptr;
  defer {
    if (was) {
      pin_put(was);
    }
  };
  if (ref) {
    was = pin_take(table->session);
    int f = col_read(table, id, true, was->held);
    if (f != 0) {
      return f < 0 ? -1
                   : sm1::seterr(sm1::SM_ERR_NOTFOUND,
                                 "column store: no row " + std::to_string(id));
    }
  }
  // 4. The write; 5. the bit at an older place.
  if ((values ? tbl_update_at(table, place, id, *values, isnull)
              : tbl_delete_at(table, place, id)) != 0 ||
      hide_seen(table, id, place) != 0 ||
      (sealed && !values && hide_sealed(table, id) != 0)) {
    return -1;
  }
  // 6. The row as it was, pinned.
  if (ref) {
    unpin(*ref);
    pin_hold_copy(was, table->def, *ref);
    was = nullptr;
    *old = {};
  }
  return 0;
}

/* Read the row with _id id into a pin; see sm3.h. */
int tbl_read(table_t *table, uint64_t id, pin_ref_t &ref,
             std::string_view &tuple) {
  int rc = read_into(table, ref, tuple, [&](sm1::rawpin_t *raw) {
    std::string key;
    return 0 != id_key(table, id, key)
               ? -1
               : sm2::rel_read(table->rel, key, raw, tuple);
  });
  return col_reread(table, id, false, rc, ref, tuple);
}

/* Read the row at key into a pin; see sm3.h. */
int tbl_read_key(table_t *table, std::string_view key, pin_ref_t &ref,
                 std::string_view &tuple) {
  return read_into(table, ref, tuple, [&](sm1::rawpin_t *raw) {
    return sm2::rel_read(table->rel, key, raw, tuple);
  });
}

/* Read the rows at keys into pins in one call; see sm3.h. */
int tbl_read_keys(table_t *table, const std::string_view *keys, size_t n,
                  pin_ref_t *refs, std::string_view *tuples, int *rc,
                  sm1::batch_iter_t *iter) {
  std::vector<pin_t *> pins(n, nullptr);
  std::vector<sm1::rawpin_t *> raws(n, nullptr);
  // Each pin given back, and each ref zero, if the read fails.
  auto give_back = [&] {
    for (size_t i = 0; i < n; i++) {
      if (pins[i]) {
        pin_put(pins[i]);
      }
      refs[i] = pin_ref_t{};
      tuples[i] = {};
    }
  };
  // A pin each: the one its ref holds, as read_into() rereads it, or
  // one from the session's pool.
  for (size_t i = 0; i < n; i++) {
    tuples[i] = {};
    pins[i] = pin_reread(refs[i]);
    if (!pins[i]) {
      pins[i] = pin_take(table->session);
    }
    raws[i] = pins[i]->raw;
  }
  if (sm2::rel_read_batch(table->rel, keys, n, raws.data(), tuples, rc, iter) !=
      0) {
    give_back();
    return -1;
  }
  for (size_t i = 0; i < n; i++) {
    if (rc[i] == 0) {
      pin_hold(pins[i], table->def, tuples[i], refs[i]);
    } else {
      pin_put(pins[i]);
      refs[i] = pin_ref_t{};
      tuples[i] = {};
    }
  }
  return 0;
}

/* Read the newest committed version of the row into a pin. */
int tbl_read_latest(table_t *table, uint64_t id, pin_ref_t &ref,
                    std::string_view &tuple) {
  int rc = read_into(table, ref, tuple, [&](sm1::rawpin_t *raw) {
    std::string key;
    return 0 != id_key(table, id, key)
               ? -1
               : sm2::rel_read_latest(table->rel, key, raw, tuple);
  });
  return col_reread(table, id, true, rc, ref, tuple);
}

/* Whether mode is a shared row mode, S or KS, writing nothing. */
static bool shared_row_mode(sm1::lockmode_t mode) {
  return mode == sm1::SM_LOCKMODE_SH || mode == sm1::SM_LOCKMODE_KS;
}

/*
 * Lock a keyless table's row with _id id, waiting or not; see sm3.h.
 * A row there is none of has nothing to lock, and a read of it then
 * finds it gone.
 */
static int lock_row(table_t *table, uint64_t id, sm1::lockmode_t mode,
                    bool nowait) {
  // Only a shared lock, S or KS, sits under a table opened to read.
  if (!shared_row_mode(mode) && need_writable(table) != 0) {
    return -1;
  }
  std::string key;
  if (0 != id_key(table, id, key)) {
    return -1;
  }
  // Held to the end of the transaction, as a write's lock is: SQL's
  // lock of a row its statement read, refused on one changed since.
  return nowait ? sm2::rel_trylock(table->rel, key, mode, true)
                : sm2::rel_lock(table->rel, key, mode, true);
}

/*
 * The newest place of row id, read at place, a row group's place
 * (../COLSTORE.md §9, §8.1):
 * 1. Its row group's newest version is place's: the row is there.
 * 2. A newer version, and the transaction sees place's: the row's rno
 *    there, and shadow set to place, for the transaction's own reads.
 * 3. A newer version, place's unseen, as a place an earlier
 *    transaction read is: the row found by its _id.
 * 4. No version: the row group is eliminated, and the row, if live,
 *    is in the delta store, as a moved-in version or a newer one.
 * Returns 0; 1 if the newest version does not hold the row, deleted
 * or updated since; 2 if the row group is eliminated; or -1.
 */
static int newest_place(table_t *table, uint64_t id, place_t &place,
                        place_t &shadow) {
  shadow = place_t();
  uint32_t ver = place.ver;
  rg_meta_t newest;
  int r = col_newest_version(table, place.rg_id, ver, newest);
  if (r < 0) {
    return -1;
  }
  // 4. The row group is gone; 1. its newest version.
  if (r == 1) {
    return 2;
  }
  if (ver == place.ver) {
    return 0;
  }
  rg_meta_t seen;
  r = col_meta_seen(table, place.rg_id, place.ver, seen);
  if (r < 0) {
    return -1;
  }
  // 3. Unseen: by its _id.
  if (r == 1) {
    int f = col_find_latest(table, id, place);
    return f < 0 ? -1 : f;
  }
  // 2. Seen: mapped.
  uint32_t rno = 0;
  if (!rg_map_rno(seen, place.rno, newest, rno)) {
    return 1;
  }
  shadow = place;
  place = {place.rg_id, ver, rno};
  return 0;
}

/*
 * Fail a write of row id, deleted in its row group: SM_ERR_UPDATED if its
 * newest version is live, in the delta store, which the caller then reads;
 * else SM_ERR_NOTFOUND.
 */
static int row_changed(table_t *table, uint64_t id) {
  // Whether it is there is all that is asked, so no row group's row is
  // read, only its place.
  std::string_view tuple;
  int r = sm2::rel_read_latest(table->rel, sm2::id_key(id), tuple);
  if (col_elsewhere(table, r)) {
    place_t place;
    r = col_find_latest(table, id, place);
  }
  if (r < 0) {
    return -1;
  }
  return r == 0 ? sm1::seterr(sm1::SM_ERR_UPDATED,
                              "column store: the row was updated since; "
                              "read it again, in the delta store")
                : sm1::seterr(sm1::SM_ERR_NOTFOUND,
                              "column store: the row was deleted");
}

/*
 * Fail a write of row id that its row group no longer holds live: as a
 * write that meets another's delete does (../COLSTORE.md §9).
 */
static int row_gone(table_t *table, uint64_t id) {
  if (table->session->level != sm1::xctlevel_t::read_committed) {
    return sm1::seterr(sm1::SM_ERR_CONFLICT,
                       "column store: the row was changed since the "
                       "snapshot");
  }
  return row_changed(table, id);
}
/*
 * Whether row id, at place, the newest one, is live, for a write that holds
 * its row group's deletes d: 0, or -1:
 * 1. Deleted by this transaction. By the running statement, or one inside
 *    it, whose write it does not see: SM_ERR_SELFMODIFIED, as a row store's
 *    write of its own row. By an earlier one: SM_ERR_UPDATED if its new
 *    version is in the delta store, else SM_ERR_NOTFOUND.
 * 2. Deleted by another. Above read committed it is one the view sees, as
 *    col_hold_deletes() failed on a later one: SM_ERR_NOTFOUND.
 * 3. At read committed, as in 1 by an earlier one (row_gone).
 */
static int need_live(table_t *table, place_t place, uint64_t id,
                     const rg_deletes_t &d) {
  // 1. Its own.
  if (col_bit(d.own, place.rno)) {
    std::vector<uint8_t> dead;
    uint32_t n = 0;
    if (col_dead(table, place.rg_id, place.ver, place.rno + 1, dead, n) != 0) {
      return -1;
    }
    if (dead.empty() || 0 == dead[place.rno]) {
      return sm1::seterr(sm1::SM_ERR_SELFMODIFIED,
                         "the row was already changed by this statement");
    }
    return row_changed(table, id);
  }
  if (!col_bit(d.base, place.rno)) {
    return 0;
  }
  // 2. and 3. Another's.
  return table->session->level != sm1::xctlevel_t::read_committed
             ? sm1::seterr(sm1::SM_ERR_NOTFOUND,
                           "column store: the row was deleted")
             : row_changed(table, id);
}

/*
 * Delete row id, at place in a row group, by a bit of its version's deletes
 * entry (../COLSTORE.md §9):
 * 1. Take X on the row group, which keeps its other writers, its
 *    compaction and its elimination out until the commit. It comes before
 *    the row's lock: a writer that held the row and waited for the row
 *    group would deadlock with one that holds the row group.
 * 2. Take the row's exclusive lock, on its _id, as any write of it
 *    does: a FOR UPDATE holder is waited for.
 * 3. The row's newest place; an eliminated row group says so.
 * 4. Hold the deletes of that version, and of the older one the snapshot
 *    sees, if it is another: a commit since the snapshot fails here.
 * 5. A row deleted already fails (need_live).
 * 6. Put the bit, and one at the older place for the transaction's own
 *    reads of that version.
 * 7. Count it for the version's compaction, at the commit
 *    (../COLSTORE.md §11.1). The transaction's first delete from the
 *    version reads the version's rows. No sealer compacts a temporary
 *    table.
 * Returns 0; 2 if the row group is eliminated, with nothing written;
 * or -1.
 */
static int mark_deleted(table_t *table, place_t place, uint64_t id) {
  if (need_writable(table) != 0) {
    return -1;
  }
  // 1. The row group's lock; 2. the row's.
  std::string key;
  if (0 != id_key(table, id, key) || 0 != lock_rg(table, place.rg_id) ||
      0 != sm2::rel_lock(table->rel, key, sm1::SM_LOCKMODE_EX, false)) {
    return -1;
  }
  // 3. The newest place.
  place_t older;
  int v = newest_place(table, id, place, older);
  if (v == 2) {
    return 2;
  }
  if (v != 0) {
    return v < 0 ? -1 : row_gone(table, id);
  }
  // 4. The deletes; 5. the row.
  rg_deletes_t *d = nullptr, *old = nullptr;
  if (col_hold_deletes(table, place.rg_id, place.ver, d) != 0 ||
      (0 != older.rg_id &&
       col_hold_deletes(table, older.rg_id, older.ver, old) != 0) ||
      need_live(table, place, id, *d) != 0) {
    return -1;
  }
  // 6. The bits.
  if (col_put_delete(table->session, *d, place.rno) != 0 ||
      (old && col_put_delete(table->session, *old, older.rno) != 0)) {
    return -1;
  }
  // 7. The count.
  if (nsp_temp == table->def->nspoid) {
    return 0;
  }
  if (0 == d->rows && 0 != col_rows(table, place.rg_id, place.ver, d->rows)) {
    return -1;
  }
  col_marks_t &m = counts_here(table->session)
                       .marks[{table->def->oid, place.rg_id, place.ver}];
  m = {m.n + 1, d->before, d->rows};
  return 0;
}

/*
 * A write of row id in the delta store, by write, after its row group
 * was eliminated (../COLSTORE.md §9): the row lives there, a
 * moved-in version or a newer one. No live row there, or in a row
 * group it was sealed into since, is a row gone since the snapshot.
 */
template <typename F>
static int eliminated_write(table_t *table, uint64_t id, F write) {
  if (write() == 0) {
    return 0;
  }
  return sm1::errnum() == sm1::SM_ERR_NOTFOUND ? row_gone(table, id) : -1;
}

/* Delete a column store table's row (place, id); see sm3.h. */
int tbl_delete_at(table_t *table, place_t place, uint64_t id) {
  // The delta store's row, or the row group's that holds it.
  if (0 == place.rg_id) {
    return tbl_delete(table, id);
  }
  int rc = mark_deleted(table, place, id);
  if (rc != 2) {
    return rc;
  }
  return eliminated_write(table, id, [&] { return tbl_delete(table, id); });
}

/* Update a column store table's row (place, id); see sm3.h. */
int tbl_update_at(table_t *table, place_t place, uint64_t id,
                  std::span<const sm2::datum_t> values,
                  std::span<const bool> isnull) {
  // The delta store's row, or the row group's that holds it.
  if (0 == place.rg_id) {
    return tbl_update(table, id, values, isnull);
  }
  resolved_t resolved;
  if (need_not_null(table, isnull) != 0 ||
      resolve_annex(table, values, isnull, resolved) != 0) {
    return -1;
  }
  int rc = mark_deleted(table, place, id);
  if (rc == 2) {
    return eliminated_write(
        table, id, [&] { return tbl_update(table, id, values, isnull); });
  }
  if (rc != 0) {
    return -1;
  }
  // The new version, in the delta store, under the row's _id: over
  // a seal's tombstone, or where no version was ever written.
  if (sm2::rel_reinsert_at(table->rel, id, values, isnull) != 0) {
    return row_failed(table);
  }
  // It grows the delta toward its seal, as an insert does (§10.4).
  return count_delta(table, values, isnull);
}

/*
 * Take a full row group's rows out of the delta store of a column store
 * table, into a new row group, in the caller's transaction
 * (../COLSTORE.md §10.1): sealed is false with too few rows, and the
 * writes made are left for the caller's abort. With too few rows, found
 * is the rows, bytes and total bytes the delta store holds.
 */
static int seal_rows(table_t *table, bool &sealed, col_delta_t &found,
                     const std::function<int()> &at_scan) {
  sealed = false;
  found = col_delta_t();
  if (!table->def->column_store) {
    return sm1::seterr(sm1::SM_ERR_INVALID, "table: " + table->def->name +
                                                " is no column store table");
  }
  if (need_writable(table) != 0) {
    return -1;
  }
  const table_def_t &def = *table->def;
  const size_t ncols = def.columns.size();
  std::vector<sm2::datum_t> d(ncols);
  std::unique_ptr<bool[]> n(new bool[ncols]);
  // 1. The delta store's rows, in _id order, and their bytes: too few
  //    of both, and there is no full row group to seal (§7).
  std::vector<uint64_t> ids;
  {
    const uint32_t max_rows = rg_rows(table->session->cat);
    const uint64_t max_bytes = rg_bytes(table->session->cat);
    const uint64_t max_total = rg_total_bytes(table->session->cat);
    uint64_t bytes = 0, total = 0;
    auto few = [&] {
      return ids.size() < max_rows && bytes < max_bytes && total < max_total;
    };
    // The scan reads at the snapshot of a statement of its own, which
    // at_scan can take first; the cursor keeps it after the statement.
    sm2::rel_scan_t *sc = nullptr;
    stmt_t outer;
    if (stmt_begin(table->session, outer) != 0) {
      return -1;
    }
    int got = (at_scan ? at_scan() : 0) == 0
                  ? sm2::rel_scan(table->rel, 0, UINT64_MAX, sc)
                  : -1;
    if (stmt_end(table->session, outer) != 0 || got != 0) {
      if (sc) {
        sm2::rel_scanend(sc);
      }
      return -1;
    }
    uint64_t id;
    std::string_view tuple;
    int rc;
    while ((rc = sm2::rel_scannxt(sc, id, tuple)) == 0) {
      ids.push_back(id);
      // The bytes count only while the rows are too few.
      if (few()) {
        uint64_t b = 0, t = 0;
        if (sm2::tup_deform(def.desc, tuple, d,
                            std::span<bool>(n.get(), ncols)) != 0 ||
            row_bytes(def, d, std::span<const bool>(n.get(), ncols), b, t) !=
                0) {
          sm2::rel_scanend(sc);
          return -1;
        }
        bytes += b;
        total += t;
      }
    }
    sm2::rel_scanend(sc);
    if (rc < 0) {
      return -1;
    }
    if (few()) {
      found.rows = ids.size();
      found.bytes = bytes;
      found.total = total;
      return 0;
    }
  }
  // The caller aborts the rows' erases: their out-of-line datums live
  // again.
  auto undo = [&]() { sm2::rel_forget(table->rel); };
  rg_build_t b;
  rg_build_begin(b, table);
  sm1::rawpin_t *pin = sm1::rawpin_new();
  defer { sm1::rawpin_free(pin); };
  // 2. Each row: locked if free now, else passed over; erased with a
  //    sealed tombstone; added to the row group, until it is full.
  for (uint64_t id : ids) {
    if (rg_build_full(b)) {
      break;
    }
    std::string key = sm2::id_key(id);
    int got = sm2::rel_trylock(table->rel, key, sm1::SM_LOCKMODE_EX, false);
    if (got < 0) {
      undo();
      return -1;
    }
    if (got == 1) {
      continue;
    }
    std::string_view old;
    if (sm2::rel_seal(table->rel, key, pin, old, true) != 0) {
      // A row changed or gone since the scan is passed over.
      sm1::errnum_t e = sm1::errnum();
      if (e == sm1::SM_ERR_UPDATED || e == sm1::SM_ERR_NOTFOUND) {
        sm1::reseterr();
        continue;
      }
      undo();
      return -1;
    }
    if (sm2::tup_deform(def.desc, old, d, std::span<bool>(n.get(), ncols)) !=
            0 ||
        rg_build_add(b, id, d, std::span<const bool>(n.get(), ncols)) != 0) {
      undo();
      return -1;
    }
  }
  // 3. Too few: no partial row group (../COLSTORE.md §10.4).
  if (!rg_build_full(b)) {
    undo();
    return 0;
  }
  // 4. The row group, then the rows' chunks out of line.
  if (rg_build_flush(b) != 0 || sm2::rel_release(table->rel) != 0) {
    undo();
    return -1;
  }
  sealed = true;
  return 0;
}

/*
 * Seal a row group of a column store table's delta; see sm3.h.
 * 1. Begin at READ COMMITTED: the seal takes no part in SSI
 *    (../COLSTORE.md §10.3).
 * 2. Open the table to write, and take a full row group's rows.
 * 3. Commit a row group sealed. Abort too few rows, or a failure,
 *    keeping the failure's error.
 */
int tbl_seal(session_t *session, uint64_t oid, bool &sealed) {
  col_delta_t found;
  return tbl_seal(session, oid, sealed, found, nullptr);
}

/*
 * As above; with too few rows, found is what the delta store holds, and
 * at_scan runs before the scan takes its snapshot; with locked, it does
 * not wait for the table's lock (colstore.h).
 */
int tbl_seal(session_t *session, uint64_t oid, bool &sealed, col_delta_t &found,
             const std::function<int()> &at_scan, bool *locked) {
  sealed = false;
  found = col_delta_t();
  // 1. A transaction of its own.
  if (sm3::begin(session, sm1::xctlevel_t::read_committed) != 0) {
    return -1;
  }
  // 2. The rows.
  table_t *t = nullptr;
  int rc = locked ? tbl_tryopen(session, oid, sm1::SM_LOCKMODE_IX, t)
                  : tbl_open(session, oid, sm1::SM_LOCKMODE_IX, t);
  if (locked) {
    *locked = rc == 1;
  }
  if (rc == 1) {
    return sm3::abort(session);
  }
  if (rc == 0) {
    rc = seal_rows(t, sealed, found, at_scan);
    tbl_close(t);
  }
  // 3. Commit, or abort.
  if (rc == 0 && sealed && sm3::commit(session) == 0) {
    return 0;
  }
  sm1::errnum_t e = rc == 0 && !sealed ? sm1::SM_OK : sm1::errnum();
  std::string msg = e == sm1::SM_OK ? std::string() : sm1::errmsg();
  // A failed commit may have aborted already: abort's own error is
  // not the one to report.
  sm3::abort(session);
  sealed = false;
  if (e == sm1::SM_OK) {
    sm1::reseterr();
    return 0;
  }
  return sm1::seterr(e, msg);
}

/*
 * Eliminate version ver of row group rg_id of a column store table,
 * each live row put
 * into its delta store as a moved-in version, counted toward its seal
 * at the commit (../COLSTORE.md §11.3).
 */
static int eliminate(table_t *table, uint64_t rg_id, uint32_t ver, bool &done) {
  col_delta_t n;
  int rc = col_eliminate(
      table, rg_id, ver,
      [&](uint64_t id, std::span<const sm2::datum_t> values,
          std::span<const bool> isnull) {
        // The row's annexed values move in as values: the annex goes
        // with its version.
        resolved_t resolved;
        uint64_t bytes = 0, total = 0;
        if (resolve_annex(table, values, isnull, resolved) != 0 ||
            row_bytes(*table->def, values, isnull, bytes, total) != 0) {
          return -1;
        }
        n.rows++;
        n.bytes += bytes;
        n.total += total;
        return sm2::rel_movein_at(table->rel, id, values, isnull) != 0
                   ? row_failed(table)
                   : 0;
      },
      done);
  if (rc == 0 && done) {
    col_delta_t &d = counts_here(table->session).inserts[table->def->oid];
    d.rows += n.rows;
    d.bytes += n.bytes;
    d.total += n.total;
  }
  return rc;
}

/* Compact a column store table's row group version; see sm3.h. */
int tbl_compact_rg(table_t *table, uint64_t rg_id, uint32_t ver, bool &done) {
  done = false;
  if (!table->def->column_store) {
    return sm1::seterr(sm1::SM_ERR_INVALID, "table: " + table->def->name +
                                                " is no column store table");
  }
  if (need_writable(table) != 0) {
    return -1;
  }
  return ver < rg_last_version ? col_compact(table, rg_id, ver, done)
                               : eliminate(table, rg_id, ver, done);
}

/* Eliminate a column store table's row group version; see sm3.h. */
int tbl_eliminate_rg(table_t *table, uint64_t rg_id, uint32_t ver, bool &done) {
  done = false;
  if (!table->def->column_store) {
    return sm1::seterr(sm1::SM_ERR_INVALID, "table: " + table->def->name +
                                                " is no column store table");
  }
  if (need_writable(table) != 0) {
    return -1;
  }
  return eliminate(table, rg_id, ver, done);
}

/* The row groups' versions a transaction sees; see sm3.h. */
int tbl_row_groups(table_t *table, std::vector<rg_info_t> &out) {
  out.clear();
  if (!table->def->column_store) {
    return sm1::seterr(sm1::SM_ERR_INVALID, "table: " + table->def->name +
                                                " is no column store table");
  }
  std::vector<sm1::fileset_t> sets;
  if (sm1::fileset_list(table->session->sm1, table->def->storeid, sets) != 0) {
    return -1;
  }
  // In (rg_id, ver) order, as fileset_list gives them.
  for (const sm1::fileset_t &f : sets) {
    rg_meta_t meta;
    uint32_t ndead = 0;
    if (rg_meta_decode(f.payload, meta) != 0 ||
        col_count_dead(table, f.rg_id, f.ver, ndead) != 0) {
      return -1;
    }
    out.push_back({f.rg_id, f.ver, meta.rows, ndead});
  }
  return 0;
}

/* The rows a version's deletes entry counts; see sm3.h. */
int tbl_rg_deletes(table_t *table, uint64_t rg_id, uint32_t ver, uint32_t &n) {
  n = 0;
  if (!table->def->column_store) {
    return sm1::seterr(sm1::SM_ERR_INVALID, "table: " + table->def->name +
                                                " is no column store table");
  }
  return col_count_dead(table, rg_id, ver, n);
}

/* Clean up an old version of a column store table; see sm3.h. */
int tbl_cleanup(table_t *table, uint64_t rg_id, uint32_t ver, bool &done) {
  done = false;
  if (!table->def->column_store) {
    return sm1::seterr(sm1::SM_ERR_INVALID, "table: " + table->def->name +
                                                " is no column store table");
  }
  if (need_writable(table) != 0) {
    return -1;
  }
  return col_cleanup(table, rg_id, ver, done);
}

/* The place of a scan's last row; see sm3.h. */
place_t tbl_scan_place(const scan_t *scan) {
  return scan->col ? col_scan_place(scan->col) : place_t();
}

/* Lock the row with _id id without writing it; see sm3.h. */
int tbl_lock(table_t *table, uint64_t id, sm1::lockmode_t mode) {
  return lock_row(table, id, mode, false);
}

/* Lock the row with _id id if it is free now; see sm3.h. */
int tbl_trylock(table_t *table, uint64_t id, sm1::lockmode_t mode) {
  return lock_row(table, id, mode, true);
}

/*
 * The row key names: its key, encoded, into k, and its _id into id,
 * a keyless table's from the key, 0 for a keyed row, which has none
 * (../ROWSTORE.md §2.2). Nothing is read.
 */
static int named(table_t *table, const row_key_t &key, std::string &k,
                 uint64_t &id) {
  id = 0;
  if (0 != sm2::rel_key(table->rel, key.values, key.isnull, k)) {
    return -1;
  }
  if (!sm2::rel_keyed(table->rel)) {
    id = static_cast<uint64_t>(sm2::datum_to_int64(key.values[0]));
  }
  return 0;
}

/* Replace the row key names; see sm3.h. */
int tbl_update(table_t *table, const row_key_t &key,
               std::span<const sm2::datum_t> values,
               std::span<const bool> isnull) {
  std::string k;
  uint64_t id;
  return 0 != named(table, key, k, id)
             ? -1
             : col_write(
                   table, id,
                   [&] {
                     return update_row(table, id, k, values, isnull, nullptr,
                                       nullptr);
                   },
                   &values, isnull, nullptr, nullptr);
}

/* As above, pinning the row replaced into ref; see sm3.h. */
int tbl_update(table_t *table, const row_key_t &key,
               std::span<const sm2::datum_t> values,
               std::span<const bool> isnull, pin_ref_t &ref,
               std::string_view &old) {
  old = {};
  std::string k;
  uint64_t id;
  return 0 != named(table, key, k, id)
             ? -1
             : col_write(
                   table, id,
                   [&] {
                     return update_row(table, id, k, values, isnull, &ref,
                                       &old);
                   },
                   &values, isnull, &ref, &old);
}

/* Delete the row key names; see sm3.h. */
int tbl_delete(table_t *table, const row_key_t &key) {
  std::string k;
  uint64_t id;
  return 0 != named(table, key, k, id)
             ? -1
             : col_write(
                   table, id,
                   [&] { return delete_row(table, k, nullptr, nullptr); },
                   nullptr, {}, nullptr, nullptr);
}

/* As above, pinning the row deleted into ref; see sm3.h. */
int tbl_delete(table_t *table, const row_key_t &key, pin_ref_t &ref,
               std::string_view &old) {
  old = {};
  std::string k;
  uint64_t id;
  return 0 != named(table, key, k, id)
             ? -1
             : col_write(
                   table, id, [&] { return delete_row(table, k, &ref, &old); },
                   nullptr, {}, &ref, &old);
}

/* Read the row key names; see sm3.h. */
int tbl_read(table_t *table, const row_key_t &key, std::string_view &tuple) {
  std::string k;
  uint64_t id;
  tuple = {};
  return 0 != named(table, key, k, id)
             ? -1
             : col_reread(table, id, false, sm2::rel_read(table->rel, k, tuple),
                          tuple);
}

/* Read the row key names into a pin; see sm3.h. */
int tbl_read(table_t *table, const row_key_t &key, pin_ref_t &ref,
             std::string_view &tuple) {
  uint64_t id = 0;
  int rc = read_into(table, ref, tuple, [&](sm1::rawpin_t *raw) {
    std::string k;
    return 0 != named(table, key, k, id)
               ? -1
               : sm2::rel_read(table->rel, k, raw, tuple);
  });
  return col_reread(table, id, false, rc, ref, tuple);
}

/* Read the newest committed version of the row key names. */
int tbl_read_latest(table_t *table, const row_key_t &key,
                    std::string_view &tuple) {
  std::string k;
  uint64_t id;
  tuple = {};
  return 0 != named(table, key, k, id)
             ? -1
             : col_reread(table, id, true,
                          sm2::rel_read_latest(table->rel, k, tuple), tuple);
}

/* As above, into a pin; see sm3.h. */
int tbl_read_latest(table_t *table, const row_key_t &key, pin_ref_t &ref,
                    std::string_view &tuple) {
  uint64_t id = 0;
  int rc = read_into(table, ref, tuple, [&](sm1::rawpin_t *raw) {
    std::string k;
    return 0 != named(table, key, k, id)
               ? -1
               : sm2::rel_read_latest(table->rel, k, raw, tuple);
  });
  return col_reread(table, id, true, rc, ref, tuple);
}

/*
 * Lock the row key names, waiting or not, as lock_row does a row
 * named by its _id.
 */
static int lock_key(table_t *table, const row_key_t &key, sm1::lockmode_t mode,
                    bool nowait) {
  // Only a shared lock, S or KS, sits under a table opened to read.
  if (!shared_row_mode(mode) && 0 != need_writable(table)) {
    return -1;
  }
  std::string k;
  uint64_t id;
  if (0 != named(table, key, k, id)) {
    return -1;
  }
  // Held to the end of the transaction, as a write's lock is: SQL's
  // lock of a row its statement read, refused on one changed since.
  return nowait ? sm2::rel_trylock(table->rel, k, mode, true)
                : sm2::rel_lock(table->rel, k, mode, true);
}

/* The encoding of a row's name; see sm3.h. */
int tbl_row_key(table_t *table, const row_key_t &key, std::string &out) {
  return sm2::rel_key(table->rel, key.values, key.isnull, out);
}

/* Lock the row key names without writing it; see sm3.h. */
int tbl_lock(table_t *table, const row_key_t &key, sm1::lockmode_t mode) {
  return lock_key(table, key, mode, false);
}

/* Lock the row key names if it is free now; see sm3.h. */
int tbl_trylock(table_t *table, const row_key_t &key, sm1::lockmode_t mode) {
  return lock_key(table, key, mode, true);
}

/* Empty the table, then reopen its rel and indexes; see sm3.h. */
int tbl_truncate(table_t *table) {
  if (!table->exclusive) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "truncate: the table is not opened exclusive");
  }
  const uint64_t oid = table->def->oid;
  std::shared_ptr<const table_def_t> def;
  if (truncate_table(table->session, oid) != 0 ||
      cat_lock_table(table->session, oid, sm1::SM_LOCKMODE_EX, def) != 0) {
    return -1;
  }
  // The handle's heap and indexes are on the old store.
  return swap_rels(table, std::move(def));
}

/*
 * Open a cursor with its pin over the rows sm2's cursor, which open
 * makes, walks.
 */
template <typename F>
static int open_scan(table_t *table, scan_t *&out, F open) {
  out = nullptr;
  pin_t *p = pin_take(table->session);
  sm2::rel_scan_t *rel = nullptr;
  if (open(rel) != 0) {
    pin_put(p);
    return -1;
  }
  out = new scan_t{rel, p};
  pin_scan_hold(p, out, table->def);
  return 0;
}

/* Open a cursor over the rows first..last, with its pin. */
int tbl_scan(table_t *table, uint64_t first, uint64_t last, scan_t *&out) {
  return tbl_scan_columns(table, {}, {}, first, last, out);
}

/*
 * Open a cursor over a column store table's columns; see sm3.h. The delta
 * store and the row group list open at one snapshot (at_one_snapshot).
 */
int tbl_scan_columns(table_t *table, std::vector<uint8_t> cols,
                     std::vector<col_bound_t> bounds, uint64_t first,
                     uint64_t last, scan_t *&out) {
  const bool col = table->def->column_store;
  auto open = [&] {
    if (open_scan(table, out, [&](sm2::rel_scan_t *&rel) {
          return sm2::rel_scan(table->rel, first, last, rel);
        }) != 0) {
      return -1;
    }
    if (col && col_open_hook) {
      col_open_hook();
    }
    if (col && col_scan_open(table, std::move(cols), std::move(bounds), first,
                             last, out->col) != 0) {
      tbl_scanend(out);
      out = nullptr;
      return -1;
    }
    return 0;
  };
  std::optional<stmt_t> snapshot;
  if ((col ? at_one_snapshot(table->session, open, &snapshot) : open()) != 0) {
    return -1;
  }
  if (col) {
    out->col->snapshot = snapshot;
    out->col_oid = table->def->oid;
    out->session = table->session;
  }
  return 0;
}

/* Open a cursor over a column store table's filtered rows; see sm3.h. */
int tbl_scan_filtered(table_t *table, std::vector<uint8_t> cols,
                      const col_filters_t &filters, uint64_t first,
                      uint64_t last, scan_t *&out) {
  if (!table->def->column_store) {
    return tbl_scan_columns(table, {}, {}, first, last, out);
  }
  // The delta store and the row group list, at one snapshot.
  std::optional<stmt_t> snapshot;
  if (at_one_snapshot(
          table->session,
          [&] {
            if (open_scan(table, out, [&](sm2::rel_scan_t *&rel) {
                  return sm2::rel_scan(table->rel, first, last, rel);
                }) != 0) {
              return -1;
            }
            if (col_open_hook) {
              col_open_hook();
            }
            if (tbl_filter_attach(table, filters, std::move(cols), first, last,
                                  out->col) != 0) {
              tbl_scanend(out);
              out = nullptr;
              return -1;
            }
            return 0;
          },
          &snapshot) != 0) {
    return -1;
  }
  out->col->snapshot = snapshot;
  // The scan owns the filter: it tests the delta rows after the row groups.
  out->filter = out->col->filter;
  out->col_oid = table->def->oid;
  out->session = table->session;
  return 0;
}

/* Open a cursor over a column store table's delta store; see colstore.h. */
int tbl_scan_delta(table_t *table, scan_t *&out) {
  return open_scan(table, out, [&](sm2::rel_scan_t *&rel) {
    return sm2::rel_scan(table->rel, 0, UINT64_MAX, rel);
  });
}

/* Open a cursor over every row in its key's order; see sm3.h. */
int tbl_scan_rows(table_t *table, scan_t *&out) {
  const index_def_t *pk = primary_of(*table->def);
  if (!pk) {
    return tbl_scan(table, 0, UINT64_MAX, out);
  }
  for (size_t i = 0; i < table->def->indexes.size(); i++) {
    if (&table->def->indexes[i] == pk) {
      if (use_index(table, i) != 0) {
        return -1;
      }
      return open_scan(table, out, [&](sm2::rel_scan_t *&rel) {
        return sm2::idx_scan_rows(table->indexes[i], nullptr, nullptr, rel);
      });
    }
  }
  return -1; /* not reached: pk is one of the table's indexes */
}

/*
 * Whether the row tuple, at key row, still has the tree entry key in
 * the table's index i: its entry, made of the row as a write would
 * make it, is key, and the row is in the index (../BTREEINDEX.md §5).
 * 1, 0, or -1 on error.
 */
static int still_has(table_t *t, size_t i, std::string_view tuple,
                     std::string_view row, std::string_view key,
                     std::string &k) {
  const table_def_t &def = *t->def;
  const index_def_t &x = def.indexes[i];
  // The row read only as far as the last column the key and the
  // evaluator read: a wide row's others cost nothing; they are null
  // to the evaluator, which reads none of them.
  size_t n = 0;
  for (int32_t att : x.key_attnums) {
    n = std::max(n, static_cast<size_t>(att + 1));
  }
  for (int32_t att : x.reads) {
    n = std::max(n, static_cast<size_t>(att + 1));
  }
  // The row's values and its entry, in buffers the thread keeps: a
  // recheck is made a row, and a row is read a few hundred
  // instructions apart. No call it makes rechecks again.
  thread_local std::vector<sm2::datum_t> d;
  thread_local std::unique_ptr<bool[]> nulls;
  thread_local size_t nulls_cap = 0;
  thread_local entry_t e;
  size_t natts = def.schema.size();
  d.assign(natts, 0);
  if (nulls_cap < natts) {
    nulls.reset(new bool[natts]);
    nulls_cap = natts;
  }
  bool *isnull = nulls.get();
  std::fill(isnull, isnull + natts, true);
  sm2::tup_reader_t reader;
  if (sm2::tup_read_begin(def.desc, tuple, reader) != 0 ||
      sm2::tup_read(reader, n, d, {isnull, natts}) != 0) {
    return -1;
  }
  vals_t r{d, {isnull, natts}};
  // A value out of line is fetched into an image of the row, so a
  // key or the evaluator reads it whole; most rows have none.
  bool out_of_line = false;
  for (const std::vector<int32_t> *atts : {&x.key_attnums, &x.reads}) {
    for (int32_t att : *atts) {
      out_of_line |= att >= 0 && is_pointer(def, r, att);
    }
  }
  if (out_of_line) {
    image_t img(r);
    if (fetch_cols(t, img, x.key_attnums) != 0 ||
        fetch_cols(t, img, x.reads) != 0 ||
        make_entry(t, i, img.row(), e) != 0) {
      return -1;
    }
    if (!e.belongs) {
      return 0;
    }
    // The image goes with this scope; the entry's key points into it.
    if (sm2::idx_entry_key(t->indexes[i], e.d(), e.null(), row, k) != 0) {
      return -1;
    }
    return k == key ? 1 : 0;
  }
  if (make_entry(t, i, r, e) != 0) {
    return -1;
  }
  if (!e.belongs) {
    return 0;
  }
  if (sm2::idx_entry_key(t->indexes[i], e.d(), e.null(), row, k) != 0) {
    return -1;
  }
  return k == key ? 1 : 0;
}

/* The most entries a tree's cursor reads the rows of in one call. */
constexpr size_t tree_batch_max = 64;

/*
 * Below this, the absolute correlation of an index's leading key with
 * the rows' order says its rows are scattered (../ROWSTORE.md §7.4).
 */
constexpr float scattered_below = 0.5f;

/*
 * Whether the last ANALYZE of t found the rows of its index i
 * scattered in the store: the correlation of the index's leading key
 * with the rows' order, its column's or its expression's, is near 0.
 * False with no statistics, or no correlation.
 */
static bool index_scattered(table_t *t, size_t i) {
  std::shared_ptr<const stats_t> stats;
  if (0 != cat_get_stats(t->session, t->def->oid, stats) || !stats) {
    return false;
  }
  const index_def_t &x = t->def->indexes[i];
  if (x.key_attnums.empty()) {
    return false;
  }
  int32_t att = x.key_attnums[0];
  for (const stat_t &st : stats->stats) {
    bool mine = att >= 0
                    ? !st.has_index && att == st.position
                    : st.has_index && x.oid == st.index && 0 == st.position;
    if (mine && st.has_correlation) {
      return std::fabs(st.correlation) < scattered_below;
    }
  }
  return false;
}

/* A batch iterator for tbl_read_keys of index's rows; see sm3.h. */
sm1::batch_iter_t *tbl_batch_iter_new(table_t *table, uint64_t index) {
  const table_def_t &def = *table->def;
  for (size_t i = 0; i < def.indexes.size(); i++) {
    if (def.indexes[i].oid == index) {
      return sm1::batch_iter_new(index_scattered(table, i));
    }
  }
  return sm1::batch_iter_new();
}

/* Entry i's key in the batch, in the cursor's copy of its leaf. */
static std::string_view batch_key(const scan_t *scan, size_t i) {
  return scan->keys[i];
}

/* Entry i's row's key in the batch, the tail of its key. */
static std::string_view batch_row(const scan_t *scan, size_t i) {
  return scan->rows[i];
}

/*
 * Read a tree's cursor's next entries, scan->batch of them or what is
 * left of the leaf the cursor copied, and their rows at the
 * transaction's snapshot, in one call (../ROWSTORE.md); the batch
 * doubles for the next.
 */
static int tree_fill(scan_t *scan) {
  table_t *t = scan->table;
  scan->at = scan->n = 0;
  scan->reread = false;
  size_t want = scan->batch;
  scan->batch = std::min(scan->batch * 2, tree_batch_max);
  if (scan->keys.size() < want) {
    // Room for the largest batch at the second, so the doubling
    // grows no array again; a probe of one row stops at the first.
    if (want > 1 && scan->keys.capacity() < tree_batch_max) {
      scan->tuples.reserve(tree_batch_max);
      scan->keys.reserve(tree_batch_max);
      scan->rows.reserve(tree_batch_max);
      scan->ids.reserve(tree_batch_max);
      scan->rcs.reserve(tree_batch_max);
      scan->cuts.reserve(tree_batch_max);
      scan->unread.reserve(tree_batch_max);
      scan->raws.reserve(tree_batch_max);
    }
    scan->keys.resize(want);
    scan->rows.resize(want);
    scan->ids.resize(want);
    scan->tuples.resize(want);
    scan->rcs.resize(want);
    scan->cuts.resize(want);
    scan->unread.resize(want);
    // The first row is read into the cursor's own pin, so a probe of
    // one row, an IN list's, makes none.
    if (scan->raws.empty()) {
      scan->raws.push_back(scan->pin->raw);
    }
    // The others from the session's pool, which an ended cursor's
    // batch filled; new ones past it.
    std::vector<sm1::rawpin_t *> &pool = scan->session->raws_free;
    while (scan->raws.size() < want) {
      if (pool.empty()) {
        scan->raws.push_back(sm1::rawpin_new());
      } else {
        scan->raws.push_back(pool.back());
        pool.pop_back();
      }
    }
  }
  scan->want_rows.clear();
  // Whether the index's keys give their columns back, found once a
  // batch, not once an entry (tbl_scan_plain()).
  scan->key_decodable = sm2::idx_decodable(t->indexes[scan->index]);
  const bool decodable = scan->entries_only && scan->key_decodable;
  while (scan->n < want && !scan->entries_done) {
    // The next entry past the leaf's would copy the next leaf over the
    // batch's keys, so the batch ends here.
    if (scan->n > 0 && 0 == sm2::idx_scan_held(scan->entries)) {
      break;
    }
    std::string_view row;
    bool cut;
    int rc = sm2::idx_scan_entry(scan->entries, scan->ids[scan->n], cut, row);
    if (rc < 0) {
      return -1;
    }
    if (rc == 1) {
      scan->entries_done = true;
      break;
    }
    scan->keys[scan->n] = sm2::idx_scan_entry_key(scan->entries);
    scan->rows[scan->n] = row;
    scan->cuts[scan->n] = cut;
    // An index-only scan's entry on a leaf all visible is every
    // snapshot's: its row goes unread where the key gives its
    // columns back (../BTREEINDEX.md §8).
    scan->unread[scan->n] =
        decodable && !cut && sm2::idx_scan_visible(scan->entries);
    if (!scan->unread[scan->n]) {
      scan->want_rows.push_back(scan->n);
    }
    scan->n++;
  }
  // The rows to read: each entry's but an unread one's, noted above.
  std::vector<size_t> &want_rows = scan->want_rows;
  if (want_rows.empty()) {
    return 0;
  }
  if (1 == want_rows.size()) {
    size_t i = want_rows[0];
    int rc = sm2::rel_read(t->rel, batch_row(scan, i), scan->raws[i],
                           scan->tuples[i]);
    scan->rcs[i] = rc;
    return rc < 0 ? -1 : 0;
  }
  size_t m = want_rows.size();
  std::vector<std::string_view> &keys = scan->read_keys;
  std::vector<std::string_view> &tuples = scan->read_tuples;
  std::vector<sm1::rawpin_t *> &raws = scan->read_raws;
  std::vector<int> &rcs = scan->read_rcs;
  keys.resize(m);
  tuples.resize(m);
  raws.resize(m);
  rcs.resize(m);
  for (size_t j = 0; j < m; j++) {
    keys[j] = batch_row(scan, want_rows[j]);
    raws[j] = scan->raws[want_rows[j]];
  }
  if (!scan->iter) {
    // Scattered rows skip the iterator from the first batch: a seek
    // costs more than a MultiGet's key, and buys one row.
    scan->iter = sm1::batch_iter_new(index_scattered(t, scan->index));
  }
  if (0 != sm2::rel_read_batch(t->rel, keys.data(), m, raws.data(),
                               tuples.data(), rcs.data(), scan->iter)) {
    return -1;
  }
  for (size_t j = 0; j < m; j++) {
    scan->tuples[want_rows[j]] = tuples[j];
    scan->rcs[want_rows[j]] = rcs[j];
  }
  return 0;
}

/*
 * A tree's cursor's next row: the next entry's row, as the
 * transaction's snapshot shows it, that still has the entry's key; an
 * entry whose row does not is dead, and skipped. The row stays in its
 * batch's raw pin, which the cursor's pin then views, until the next
 * batch is read.
 */
static int tree_next(scan_t *scan, uint64_t &id, std::string_view &tuple) {
  table_t *t = scan->table;
  for (;;) {
    if (scan->at == scan->n) {
      if (scan->entries_done) {
        return 1;
      }
      if (tree_fill(scan) != 0) {
        return -1;
      }
      if (scan->n == 0) {
        return 1;
      }
    }
    size_t i = scan->at++;
    scan->last = i;
    if (scan->reread && !scan->unread[i]) {
      // The entry remains at its position, but rollback may have
      // changed its row. Read pending rows at the current view; an
      // entry that went unread still does.
      scan->rcs[i] = sm2::rel_read(t->rel, batch_row(scan, i), scan->raws[i],
                                   scan->tuples[i]);
      if (scan->rcs[i] < 0) {
        return -1;
      }
    }
    if (scan->unread[i]) {
      id = scan->ids[i];
      tuple = {};
      return 0;
    }
    if (scan->rcs[i] != 0) {
      continue;
    }
    int rc = still_has(t, scan->index, scan->tuples[i], batch_row(scan, i),
                       batch_key(scan, i), scan->key);
    if (rc < 0) {
      return -1;
    }
    if (rc == 1) {
      id = scan->ids[i];
      tuple = scan->tuples[i];
      return 0;
    }
  }
}

} // namespace sm3

namespace {

/*
 * Add a unique tree's entry e, of index i, for the row with key row
 * (../BTREEINDEX.md §7).
 * 1. Judge each other entry of its key by its row's newest version,
 *    past the snapshot.
 * 2. A row committed, or this transaction's own, that still has the
 *    entry's key is a duplicate: fail with SM_ERR_DUPKEY.
 * 3. A row another transaction is still writing: wait for it,
 *    outside every latch, and check the key again from step 1.
 * 4. Take any other entry as dead.
 */
int unique_tree_insert(sm3::table_t *t, size_t i, const entry_t &e,
                       const picked_t &inc, std::string_view row) {
  sm3::pin_t *p = sm3::pin_take(t->session);
  uint64_t writer = 0;
  std::string kb;
  int rc;
  for (;;) {
    rc = sm2::idx_insert_unique(
        t->indexes[i], e.d(), e.null(), row, inc.d(), inc.null(),
        [&](std::string_view r, std::string_view key) {
          // Its own row's entry, an earlier key of it gone back to:
          // no other row's.
          if (r == row) {
            return 0;
          }
          std::string_view tuple;
          int n = sm2::rel_read_newest(t->rel, r, p->raw, tuple, writer);
          if (n != 0) {
            return n < 0 ? -1 : n == 1 ? 0 : 2;
          }
          int h = sm3::still_has(t, i, tuple, r, key, kb);
          if (h <= 0) {
            return h;
          }
          sm1::seterr(sm1::SM_ERR_DUPKEY, "duplicate key in unique index " +
                                              t->def->indexes[i].name);
          return 1;
        });
    sm1::unpin(p->raw);
    if (rc != 2) {
      break;
    }
    // Every latch is let go: wait for the writer, then look again.
    if (sm1::wait_writer(t->session->sm1, writer) != 0) {
      rc = -1;
      break;
    }
  }
  sm3::pin_put(p);
  return rc;
}

/*
 * The row a unique tree's key e names (../BTREEINDEX.md §7), as idx_find
 * and idx_find_latest give a unique index's: 0 with its _id and key
 * in row, 1 if no row has the key, -1.
 * 1. Return 1 for a key with a null column, which is no row's.
 * 2. Read the row of each entry of the key: as the snapshot shows
 *    it, or with now, its newest version.
 * 3. With now, if a writer of the row is running, wait for it and
 *    look the key up again from step 2.
 * 4. Take the first row that still has the key.
 * 5. With now, lock the row shared, as idx_find_latest locks the key.
 */
int tree_find(sm3::table_t *t, size_t i, const entry_t &e, bool now,
              uint64_t &found, std::string &row) {
  for (size_t j = 0; j < e.key.size(); j++) {
    if (e.key_null[j]) {
      return 1;
    }
  }
  sm2::bound_t b{e.d(), e.null(), true};
  sm3::pin_t *p = sm3::pin_take(t->session);
  std::string kb, matched;
  int rc;
  for (;;) {
    sm2::index_scan_t *scan = nullptr;
    if (sm2::idx_scan(t->indexes[i], &b, &b, scan) != 0) {
      rc = -1;
      break;
    }
    uint64_t writer = 0;
    rc = 1;
    for (;;) {
      std::string_view r;
      bool cut;
      int n = sm2::idx_scan_entry(scan, found, cut, r);
      if (n != 0) {
        rc = n < 0 ? -1 : 1;
        break;
      }
      std::string key(sm2::idx_scan_entry_key(scan));
      std::string_view tuple;
      n = now ? sm2::rel_read_newest(t->rel, r, p->raw, tuple, writer)
              : sm2::rel_read(t->rel, r, p->raw, tuple);
      if (n < 0) {
        rc = -1;
        break;
      }
      if (n == 2) {
        rc = 2;
        break;
      }
      if (n == 1) {
        continue;
      }
      int h = sm3::still_has(t, i, tuple, r, key, kb);
      if (h < 0) {
        rc = -1;
        break;
      }
      if (h == 1) {
        row.assign(r);
        matched = key;
        rc = 0;
        break;
      }
    }
    sm2::idx_scanend(scan);
    sm1::unpin(p->raw);
    if (rc == 0 && now) {
      // The row locked, as idx_find_latest locks the key; a writer
      // that got in first is waited for by the lock.
      if (sm2::rel_lock(t->rel, row, sm1::SM_LOCKMODE_SH) != 0) {
        rc = -1;
        break;
      }
      // A lock without an uncommitted version may have blocked us.
      // Check the row again under the lock before calling it a match.
      std::string_view latest;
      int n = sm2::rel_read_latest(t->rel, row, p->raw, latest);
      if (n < 0 && sm1::SM_ERR_MOVED == sm1::errnum()) {
        n = 1;
      }
      if (n < 0) {
        rc = -1;
        break;
      }
      int h = 0 == n ? sm3::still_has(t, i, latest, row, matched, kb) : 0;
      if (0 != h) {
        rc = h < 0 ? -1 : 0;
        break;
      }
      sm1::unpin(p->raw);
      // Deleted, moved, or changed its key: find the current owner.
      continue;
    }
    if (rc != 2) {
      break;
    }
    // Every latch is let go: wait for the writer, then look again.
    if (sm1::wait_writer(t->session->sm1, writer) != 0) {
      rc = -1;
      break;
    }
  }
  sm3::pin_put(p);
  return rc;
}

} // namespace

namespace sm3 {

/* Open a cursor over the primary key's rows, with its pin; see sm3.h. */
int tbl_idx_scan_rows(table_t *table, uint64_t index, const sm2::bound_t *lo,
                      const sm2::bound_t *hi, scan_t *&out, bool *widened) {
  const table_def_t &def = *table->def;
  for (size_t i = 0; i < def.indexes.size(); i++) {
    const index_def_t &x = def.indexes[i];
    if (x.oid != index) {
      continue;
    }
    if (!(x.primary || x.tree) || !index_usable(table->session, def, index)) {
      return sm1::seterr(sm1::SM_ERR_INVALID,
                         "table: index " + x.name +
                             " is not the primary key or a tree, or not "
                             "usable");
    }
    if (use_index(table, i) != 0) {
      return -1;
    }
    if (x.tree) {
      pin_t *p = pin_take(table->session);
      sm2::index_scan_t *entries = nullptr;
      if (sm2::idx_scan(table->indexes[i], lo, hi, entries, widened) != 0) {
        pin_put(p);
        return -1;
      }
      out = new scan_t{nullptr, p, entries, table, i, table->session};
      pin_scan_hold(p, out, table->def);
      return 0;
    }
    return open_scan(table, out, [&](sm2::rel_scan_t *&rel) {
      return sm2::idx_scan_rows(table->indexes[i], lo, hi, rel, widened);
    });
  }
  return sm1::seterr(sm1::SM_ERR_NOTFOUND,
                     "table: no index " + std::to_string(index));
}

namespace {

/*
 * The next row, in the cursor's pin, which ref then names: tbl_scannxt's
 * body. A row group's row is its tuple in tuple if bytes; else its
 * datums in the pin, and tuple empty (../COLSTORE.md §12.3).
 */
int scan_next(scan_t *scan, uint64_t &id, pin_ref_t &ref,
              std::string_view &tuple, bool bytes) {
  ref = pin_ref_t{};
  if (scan->closed) {
    tuple = {};
    return sm1::seterr(sm1::SM_ERR_SCANCLOSED, "table: cursor is closed");
  }
  int rc = 1;
  // A column store table's row groups, then its delta store's rows.
  if (scan->col) {
    tuple = {};
    rc = bytes ? col_scan_next(scan->col, id, tuple)
               : col_scan_row(scan->col, id);
    if (rc == 1) {
      col_scan_close(scan->col);
      scan->col = nullptr;
    }
  }
  if (!scan->col && rc == 1) {
    // A delta row that no predicate of the filter lets through is passed
    // over: the caller tests each row it gets, as any.
    bool keep;
    do {
      keep = true;
      rc = scan->entries ? tree_next(scan, id, tuple)
                         : sm2::rel_scannxt(scan->rel, id, tuple);
      if (rc == 0 && scan->col_oid != 0) {
        scan->delta_rows++;
        scan->delta_bytes += tuple.size();
      }
      if (0 == rc && scan->filter &&
          col_filter_delta_row(scan->filter, tuple, keep) != 0) {
        return -1;
      }
    } while (0 == rc && !keep);
  }
  // A row group's row: its _id, from which tbl_scan_key makes its
  // key, as the delta store would name it, only if asked.
  if (scan->col_oid != 0) {
    scan->col_row = 0 == rc && nullptr != scan->col;
    // At the end of the scan the caller's id is not set: do not read it.
    if (scan->col_row) {
      scan->col_id = id;
    }
    scan->col_key.clear();
  }
  // Every ref to the row before goes stale, whatever comes next.
  if (0 == rc && !bytes && nullptr != scan->col) {
    pin_scan_datums(scan->pin, scan->col->values.data(),
                    scan->col->isnull.get());
  } else {
    pin_scan_move(scan->pin, rc == 0 ? tuple : std::string_view());
  }
  // An entry handed out with its row unread names no row.
  if (rc == 0 && !(scan->entries && scan->unread[scan->last])) {
    ref = pin_ref_t{scan->pin, scan->pin->gen};
  }
  return rc;
}

} // namespace

/* The next row, in the cursor's pin, and its bytes; see sm3.h. */
int tbl_scannxt(scan_t *scan, uint64_t &id, pin_ref_t &ref,
                std::string_view &tuple) {
  return scan_next(scan, id, ref, tuple, true);
}

/* The next row, in the cursor's pin alone; see sm3.h. */
int tbl_scannxt(scan_t *scan, uint64_t &id, pin_ref_t &ref) {
  std::string_view tuple;
  return scan_next(scan, id, ref, tuple, false);
}

namespace {

/*
 * Owned arrays of one fixed-width column, for delta rows or for a column
 * added after the seal: n rows of width bytes each, and a flag byte a row
 * if any is null.
 */
struct fixed_batch_t {
  uint32_t n = 0;
  std::vector<uint8_t> values;
  std::vector<uint8_t> flags;
  // A variable-width column: the varlenas one after another in bytes, from
  // the offsets, and a pointer to each, which finish() makes.
  std::vector<uint8_t> bytes;
  std::vector<size_t> offsets;
  std::vector<const char *> pointers;

  /* Make the pointers of a variable-width column, after its last row. */
  void finish() {
    pointers.resize(offsets.size());
    for (size_t r = 0; r < offsets.size(); ++r)
      pointers[r] = reinterpret_cast<const char *>(bytes.data() + offsets[r]);
  }

  /* Expose the values in ty's flat layout. */
  ty_chunk_vec_t view() const {
    const void *at = pointers.empty()
                         ? static_cast<const void *>(values.data())
                         : static_cast<const void *>(pointers.data());
    return {n, at, nullptr, 0, flags.empty() ? nullptr : flags.data()};
  }
};

/* The bytes of a varlena at p, its header included: 1-byte, 4-byte, or an
 * external pointer's (sm2's TOAST or annex pointer, a fixed length). */
size_t varlena_bytes(const char *p) {
  const uint8_t b = static_cast<uint8_t>(p[0]);
  if (b == 0x01)
    return static_cast<uint8_t>(p[1]) == sm2::annex_tag ? sm2::annex_ptr_len
                                                        : sm2::toast_ptr_len;
  if (b & 1)
    return b >> 1;
  uint32_t h;
  memcpy(&h, p, sizeof h);
  return h >> 2;
}

// A datum's low bytes are its value, as sm2.h says: the copy below reads
// them in the order of the machine's bytes.
static_assert(std::endian::native == std::endian::little);

/*
 * Make the column's vector of n rows for a row group sealed before the
 * column was added: its missing value, or null, in every row.
 */
int missing_vec(const column_def_t &col, uint32_t n, ty_chunk_vec_t &vec,
                std::shared_ptr<const void> &owner) {
  auto block = std::make_shared<fixed_batch_t>();
  block->n = n;
  if (col.type->len < 0) {
    // A variable-width column: the varlena once, and n pointers to it; or an
    // empty varlena a row, null.
    static const char empty[] = "\x03";
    const std::string &m = col.missing ? *col.missing : std::string(empty, 1);
    block->bytes.assign(m.begin(), m.end());
    block->offsets.assign(n, 0);
    block->finish();
    if (!col.missing)
      block->flags.assign(n, TY_VEC_NULL);
    vec = block->view();
    owner = std::move(block);
    return 0;
  }
  const size_t width = col.type->len;
  block->values.assign(width * n, 0);
  if (col.missing) {
    if (col.missing->size() != width)
      return sm1::seterr(sm1::SM_ERR_CORRUPT, "invalid missing value");
    for (uint32_t r = 0; r < n; ++r)
      memcpy(&block->values[width * r], col.missing->data(), width);
  } else {
    block->flags.assign(n, TY_VEC_NULL);
  }
  vec = block->view();
  owner = std::move(block);
  return 0;
}

} // namespace

/* Read sealed vectors and pack delta rows; see sm3.h. */
int tbl_vec_batch_next(scan_t *scan, std::span<const int32_t> attnums,
                       uint32_t max_delta, ty_chunk_vec_t *vecs,
                       std::shared_ptr<const void> *owners,
                       std::vector<uint8_t> &deleted) {
  if (scan->closed)
    return sm1::seterr(sm1::SM_ERR_SCANCLOSED, "table: cursor is closed");

  const table_def_t &def = *scan->pin->def;
  while (scan->col) {
    auto *col = scan->col;
    // A batch gives no _id: the _id CG is not read, and the row group's
    // metadata has its row count.
    const int rc = col_scan_advance(col, false);
    if (rc != 0) {
      if (rc < 0)
        return -1;
      col_scan_close(col);
      scan->col = nullptr;
      break;
    }
    rg_read_t &rg = col->rg;
    const uint32_t n = rg.meta.rows;
    if (rg.ndeleted == n) {
      rg_read_close(rg);
      col->open = false;
      continue;
    }
    for (size_t i = 0; i < attnums.size(); ++i) {
      const int32_t attnum = attnums[i];
      // A column named twice shares its first vector: the scan hands the
      // decoded group out once.
      size_t first = 0;
      while (attnums[first] != attnum)
        ++first;
      if (first < i) {
        vecs[i] = vecs[first];
        owners[i] = owners[first];
      } else if (rg.cgs[attnum]) {
        if (sm2::cg_rows(rg.cgs[attnum]) != n)
          return sm1::seterr(sm1::SM_ERR_CORRUPT,
                             "column group and row group have different sizes");
        // The decoded CG owns the vector independently of the scan.
        std::shared_ptr<sm2::cg_t> cg(std::exchange(rg.cgs[attnum], nullptr),
                                      sm2::cg_close);
        sm2::cg_vec(cg.get(), vecs[i]);
        owners[i] = std::move(cg);
      } else if (missing_vec(def.columns[attnum], n, vecs[i], owners[i]) != 0) {
        return -1;
      }
    }
    if (rg.ndeleted)
      deleted = std::move(rg.deleted);
    else
      deleted.clear();
    rg_read_close(rg);
    col->open = false;
    return 0;
  }

  // The delta rows: each row's tuple is decoded once, for every column.
  // A column named twice shares its first vector.
  std::vector<size_t> first_col(attnums.size());
  std::vector<fixed_batch_t> blocks(attnums.size());
  std::vector<size_t> widths(attnums.size());
  for (size_t i = 0; i < attnums.size(); ++i) {
    size_t first = 0;
    while (attnums[first] != attnums[i])
      ++first;
    first_col[i] = first;
    if (first < i)
      continue;
    widths[i] = def.columns[attnums[i]].type->len;
    // A variable-width column's width is -1: it is read as varlenas.
    if (def.columns[attnums[i]].type->len >= 0)
      blocks[i].values.reserve(widths[i] * max_delta);
  }
  uint32_t rows = 0;
  for (; rows < max_delta; ++rows) {
    uint64_t id;
    pin_ref_t ref;
    std::string_view tuple;
    const int rc = scan_next(scan, id, ref, tuple, true);
    if (rc != 0) {
      if (rc < 0)
        return -1;
      break;
    }
    for (size_t i = 0; i < attnums.size(); ++i) {
      if (first_col[i] < i)
        continue;
      fixed_batch_t &b = blocks[i];
      sm2::datum_t value;
      bool isnull;
      if (0 != sm2::tup_decode(def.desc, tuple, attnums[i], value, isnull))
        return -1;
      // The flags come with the first null: the rows before it are valid.
      if (isnull && b.flags.empty())
        b.flags.assign(rows, 0);
      if (isnull || !b.flags.empty())
        b.flags.push_back(isnull ? TY_VEC_NULL : 0);
      if (def.columns[attnums[i]].type->len < 0) {
        // The varlena's bytes are copied: the tuple goes with the next row.
        static const char empty[] = "\x03";
        const char *p = isnull ? empty : reinterpret_cast<const char *>(value);
        const size_t len = isnull ? 1 : varlena_bytes(p);
        // A 4-byte header (low bit clear) starts on a 4-byte boundary, as
        // ty_chunk_vec_t asks; the buffer's own start is aligned.
        if (!(static_cast<uint8_t>(p[0]) & 1))
          b.bytes.resize((b.bytes.size() + 3) & ~size_t{3}, 0);
        b.offsets.push_back(b.bytes.size());
        b.bytes.insert(b.bytes.end(), p, p + len);
        continue;
      }
      if (!def.columns[attnums[i]].type->byval) {
        // A fixed type by reference (uuid, interval, decimal128, name): the
        // datum points at its widths[i] bytes. A null is zero bytes.
        const auto *bytes = reinterpret_cast<const uint8_t *>(value);
        if (isnull)
          b.values.insert(b.values.end(), widths[i], 0);
        else
          b.values.insert(b.values.end(), bytes, bytes + widths[i]);
        continue;
      }
      if (isnull)
        value = 0;
      const auto *bytes = reinterpret_cast<const uint8_t *>(&value);
      b.values.insert(b.values.end(), bytes, bytes + widths[i]);
    }
  }
  if (0 == rows)
    return 1;
  for (size_t i = 0; i < attnums.size(); ++i) {
    if (first_col[i] < i) {
      vecs[i] = vecs[first_col[i]];
      owners[i] = owners[first_col[i]];
      continue;
    }
    auto block = std::make_shared<fixed_batch_t>(std::move(blocks[i]));
    block->n = rows;
    block->finish();
    vecs[i] = block->view();
    owners[i] = std::move(block);
  }
  deleted.clear();
  return 0;
}

/* Hand out a tree's entries with their rows unread; see sm3.h. */
int tbl_scan_entries_only(scan_t *scan) {
  if (scan->closed) {
    return sm1::seterr(sm1::SM_ERR_SCANCLOSED, "table: cursor is closed");
  }
  if (!scan->entries) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "table: only a tree's cursor hands out entries");
  }
  scan->entries_only = true;
  return 0;
}

/* The key columns of a tree's cursor's last entry; see sm3.h. */
int tbl_scan_cols(scan_t *scan, std::span<sm2::datum_t> values,
                  std::span<bool> isnull) {
  if (scan->closed || !scan->entries || 0 == scan->n) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "table: no tree entry to give the columns of");
  }
  size_t i = scan->last;
  return sm2::idx_entry_cols(scan->table->indexes[scan->index],
                             batch_key(scan, i), scan->cuts[i], scan->datums,
                             values, isnull);
}

/* Whether the last tree entry's key gives its columns back; see sm3.h. */
bool tbl_scan_plain(const scan_t *scan) {
  return !scan->closed && scan->entries && 0 != scan->n &&
         !scan->cuts[scan->last] && scan->key_decodable;
}

/* The next row's bytes; see sm3.h. */
int tbl_scannxt(scan_t *scan, uint64_t &id, std::string_view &tuple) {
  pin_ref_t ref;
  return tbl_scannxt(scan, id, ref, tuple);
}

/* Aim a tree's cursor of rows at new bounds; see sm3.h. */
int tbl_scan_rebound(scan_t *scan, const sm2::bound_t *lo,
                     const sm2::bound_t *hi, bool *widened) {
  if (scan->closed) {
    return sm1::seterr(sm1::SM_ERR_SCANCLOSED, "table: cursor is closed");
  }
  if (!scan->entries) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "table: only a tree's cursor is aimed again");
  }
  if (sm2::idx_scan_rebound(scan->entries, lo, hi, widened) != 0) {
    return -1;
  }
  // Its batch, read under the old bounds, goes; its buffers stay.
  pin_scan_move(scan->pin, std::string_view());
  scan->at = scan->n = 0;
  scan->batch = 1;
  scan->entries_done = false;
  return 0;
}

/* Move the cursor forward to _id id; see sm3.h. */
int tbl_scan_seek(scan_t *scan, uint64_t id) {
  if (scan->entries) {
    return sm1::seterr(sm1::SM_ERR_INVALID, "table: a tree's cursor seeks "
                                            "no row");
  }
  return sm2::rel_scan_seek(scan->rel, id);
}

/* Move a cursor in key order forward to a key; see sm3.h. */
int tbl_scan_seek_key(scan_t *scan, std::string_view key) {
  if (scan->entries) {
    return sm1::seterr(sm1::SM_ERR_INVALID, "table: a tree's cursor seeks "
                                            "no row");
  }
  return sm2::rel_scan_seek_key(scan->rel, key);
}

/* The key of the cursor's last row; see sm3.h. */
std::string_view tbl_scan_key(const scan_t *scan) {
  if (scan->closed) {
    return {};
  }
  if (scan->entries) {
    // Before the first row a tree's cursor has no key.
    return 0 == scan->at ? std::string_view() : batch_row(scan, scan->at - 1);
  }
  if (scan->col_row) {
    if (scan->col_key.empty()) {
      scan->col_key = sm2::id_key(scan->col_id);
    }
    return scan->col_key;
  }
  return sm2::rel_scan_key(scan->rel);
}

/* Close a cursor, releasing its pin; see sm3.h. */
void tbl_scanend(scan_t *scan) {
  if (!scan) {
    return;
  }
  col_scan_close(scan->col);
  col_scan_filter_free(scan->filter);
  // A delta store a scan found that long, or that large, is queued
  // for its seal: a restart loses the inserts' counts
  // (../COLSTORE.md §10.4).
  if (scan->col_oid != 0 && scan->session &&
      (scan->delta_rows >= rg_rows(scan->session->cat) ||
       scan->delta_bytes >= rg_bytes(scan->session->cat))) {
    sealer_enqueue(scan->session->cat, scan->col_oid);
  }
  sm2::rel_scanend(scan->rel);
  sm2::idx_scanend(scan->entries);
  pin_release(scan->pin);
  delete scan;
}

/* Open a cursor over one of the table's indexes; see sm3.h. */
int tbl_idx_scan(table_t *table, uint64_t index, const sm2::bound_t *lo,
                 const sm2::bound_t *hi, sm2::index_scan_t *&out,
                 bool *widened) {
  const table_def_t &def = *table->def;
  for (size_t i = 0; i < def.indexes.size(); i++) {
    if (def.indexes[i].oid == index) {
      if (!index_usable(table->session, def, index)) {
        return sm1::seterr(sm1::SM_ERR_INVALID,
                           "table: index " + def.indexes[i].name +
                               " is not usable by this snapshot");
      }
      if (use_index(table, i) != 0) {
        return -1;
      }
      return sm2::idx_scan(table->indexes[i], lo, hi, out, widened);
    }
  }
  return sm1::seterr(sm1::SM_ERR_NOTFOUND,
                     "table: no index " + std::to_string(index));
}

/* The rows' bytes, in files and in memtables; see sm3.h. */
int tbl_size(table_t *table, uint64_t &disk, uint64_t &mem, bool old,
             uint64_t *raw, uint64_t *sealed) {
  if (sm2::relid_size(table->session->sm1, table->def->storeid, heap_relid,
                      disk, mem, old, raw) != 0) {
    return -1;
  }
  // A column store table's row groups are in files, outside RocksDB:
  // their CGs' bytes count as the heap's (../COLSTORE.md §7). raw
  // leaves them out: they are compressed, and compare with no mem.
  uint64_t cgs = 0, rows = 0;
  if (table->def->column_store) {
    if (0 != col_bytes(table, cgs, rows)) {
      return -1;
    }
    disk += cgs;
  }
  if (sealed) {
    *sealed = rows;
  }
  return 0;
}

/* One index's bytes, in files and in memtables. */
int tbl_idx_size(table_t *table, uint64_t index, uint64_t &disk,
                 uint64_t &mem) {
  for (const index_def_t &x : table->def->indexes) {
    if (x.oid == index) {
      // A primary key's entries are the rows, which tbl_size counts:
      // it adds nothing to them.
      if (x.primary) {
        disk = mem = 0;
        return 0;
      }
      // A tree's entries are its pages.
      if (x.tree) {
        return sm2::idx_tree_size(table->session->sm1, table->def->storeid,
                                  x.relid, disk, mem);
      }
      return sm2::relid_size(table->session->sm1, table->def->storeid, x.relid,
                             disk, mem);
    }
  }
  return sm1::seterr(sm1::SM_ERR_NOTFOUND,
                     "table: no index " + std::to_string(index));
}

/* N, the last _id the table's sequence handed out, 0 if none. */
int tbl_id_limit(table_t *table, uint64_t &n) {
  int rc = sm1::lastseq(table->session->sm1, table->def->id_seq, n);
  // A sequence that never handed out an _id: no row ever was.
  if (rc == 1) {
    n = 0;
    return 0;
  }
  return rc;
}

/* The keys at fractions of the table's rows' bytes; see sm3.h. */
int tbl_keys_at(table_t *table, std::span<const double> fs,
                std::vector<std::string> &keys) {
  return sm2::rel_keys_at(table->rel, fs, keys);
}

/* The bytes of the table's rows in a key range; see sm3.h. */
int tbl_range_size(table_t *table, std::string_view lo, const std::string *hi,
                   uint64_t &out) {
  return sm2::rel_range_size(table->rel, lo, hi, out);
}

/* The sorted runs a lookup in the table's store may visit. */
int tbl_probes(table_t *table, uint64_t &n) {
  return sm1::probes(table->session->sm1, table->def->storeid, n);
}

/*
 * Judge index i's tree entry key by its row: 1 dead, the row settled
 * and gone or of another key; 2 settled and live; 0 not settled; or
 * -1 (../BTREEINDEX.md §9).
 */
static int judge_entry(table_t *table, size_t i, sm1::rawpin_t *pin,
                       std::string_view row, std::string_view key) {
  std::string_view tuple;
  int r = sm2::rel_read_settled(table->rel, row, pin, tuple);
  if (r != 0) {
    return r < 0 ? -1 : r == 1 ? 1 : 0;
  }
  std::string k;
  r = still_has(table, i, tuple, row, key, k);
  return r < 0 ? -1 : r == 0 ? 1 : 2;
}

/*
 * Reap a leaf with no transaction and no lock; see sm3.h.
 * 1. Make the table's rel and indexes from def, which reads nothing.
 * 2. Find the index by its relid. Gone, there is nothing to reap.
 * 3. Reap the leaf. After each row is read, compare the catalog's
 *    publishes with those noted before def was fetched. If they moved,
 *    def may be stale for that row, so leave its entry in doubt. A
 *    commit publishes before any later commit, so a row written under
 *    a newer definition is read only after the count moved.
 */
int tbl_reap_leaf(session_t *session, std::shared_ptr<const table_def_t> def,
                  uint64_t publishes, uint16_t relid, uint64_t pageid,
                  bool &doubt) {
  std::unique_ptr<table_t, void (*)(table_t *)> t(new table_t, tbl_close);
  t->session = session;
  t->def = std::move(def);
  t->writable = false;
  t->exclusive = false;
  t->fresh = false;
  t->settled = true;
  load_states(t.get());
  if (open_rels(t.get()) != 0) {
    return -1;
  }
  const table_def_t &d = *t->def;
  size_t i = 0;
  while (i < d.indexes.size() &&
         (d.indexes[i].relid != relid || !d.indexes[i].tree)) {
    i++;
  }
  if (i == d.indexes.size()) {
    return 1;
  }
  if (use_index(t.get(), i) != 0) {
    return -1;
  }
  pin_t *p = pin_take(session);
  defer { pin_put(p); };
  size_t removed = 0;
  return sm2::idx_reap_leaf(
      t->indexes[i], pageid,
      [&](std::string_view row, std::string_view key) {
        int r = judge_entry(t.get(), i, p->raw, row, key);
        sm1::unpin(p->raw);
        return r > 0 && cat_publishes(session) != publishes ? 0 : r;
      },
      removed, doubt);
}

/*
 * Reap the table's trees, then compact its store into one sorted run
 * (../BTREEINDEX.md §9.2). The reap writes pages, so it goes first: the
 * compaction then takes them in, and a lookup visits one sorted run.
 * 1. For a temporary table's tree, whose leaves are never queued, walk
 *    every leaf.
 * 2. For any other tree, take its pages off the btree reaper's queue and
 *    reap each. A leaf not on the queue is not read.
 * 3. Put a page left with an entry in doubt back, to wait.
 * 4. Compact the store.
 * An interrupt that stops the caller's work ends it between two pages, or
 * in the compaction, with SM_ERR_INTERRUPTED. The pages not reaped go
 * back on the queue.
 */
int tbl_compact(table_t *table) {
  // Each tree's dead entries go: an entry whose row, settled, is gone
  // or has another key (../BTREEINDEX.md §9). One whose row a snapshot may
  // still see otherwise stays, for a later vacuum. Only an entry in
  // doubt is read, and a leaf with none left is set all visible
  // (../BTREEINDEX.md §9).
  const table_def_t &def = *table->def;
  btree_reaper_t *btree_reaper = table->session->cat->btree_reaper.get();
  for (size_t i = 0; i < def.indexes.size(); i++) {
    if (!def.indexes[i].tree) {
      continue;
    }
    if (use_index(table, i) != 0) {
      return -1;
    }
    pin_t *p = pin_take(table->session);
    defer {
      sm1::unpin(p->raw);
      pin_put(p);
    };
    auto dead = [&](std::string_view row, std::string_view key) {
      return judge_entry(table, i, p->raw, row, key);
    };
    size_t removed = 0;
    if (nullptr == btree_reaper || nsp_temp == def.nspoid) {
      if (sm2::idx_vacuum(table->indexes[i], dead, removed) != 0) {
        return -1;
      }
      continue;
    }
    // The pages are off the queue and their filter bits clear before
    // they are read, so a change after queues a page again.
    std::vector<reap_page_t> pages;
    btree_reaper->queue.extract(def.storeid, def.indexes[i].relid, pages);
    uint64_t watermark = sm1::gc_watermark(table->session->sm1) + 1;
    for (size_t k = 0; k < pages.size(); k++) {
      bool doubt = false;
      size_t n = 0;
      // 1 is a page that is no leaf now: page 0 split. Nothing to reap.
      int rc = sm_should_stop()
                   ? sm1::seterr(sm1::SM_ERR_INTERRUPTED,
                                 "compact a table: interrupted")
                   : sm2::idx_reap_leaf(table->indexes[i], pages[k].pageid,
                                        dead, n, doubt);
      if (rc < 0) {
        // The pages not yet read go back: the queue is a hint, but
        // these were found.
        for (size_t j = k; j < pages.size(); j++) {
          btree_reaper->queue.wait(pages[j], 0);
        }
        return -1;
      }
      if (doubt) {
        btree_reaper->queue.wait(pages[k], watermark);
      }
    }
  }
  return sm1::compact(table->session->sm1, def.storeid) != 0 ? -1 : 0;
}

/* One batch of an index's build; see sm3.h. */
int tbl_index_backfill(table_t *table, uint64_t index, std::string_view from,
                       size_t max_rows, std::string &next, bool &done) {
  if (need_writable(table) != 0) {
    return -1;
  }
  const table_def_t &def = *table->def;
  size_t i = 0;
  while (i < def.indexes.size() && def.indexes[i].oid != index) {
    i++;
  }
  if (i == def.indexes.size()) {
    return sm1::seterr(sm1::SM_ERR_NOTFOUND,
                       "table: no index " + std::to_string(index));
  }
  const index_def_t &x = def.indexes[i];
  if (table->states[i] != index_state_t::pending || x.primary) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "index build: index " + x.name +
                           " is not pending, or is the rows' own key");
  }
  // Rows another transaction may write are read at their newest
  // version, which only READ COMMITTED can do.
  bool rc = table->session->level == sm1::xctlevel_t::read_committed;
  if (!table->fresh && !rc) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "index build: not at READ COMMITTED");
  }
  // The batch's rows, in key order from from on, each with its
  // _id; their tuples are read again below.
  std::vector<std::pair<uint64_t, std::string>> rows;
  scan_t *scan = nullptr;
  if (0 != tbl_scan_rows(table, scan)) {
    return -1;
  }
  uint64_t id;
  std::string_view tuple;
  int more = !from.empty() && 0 != tbl_scan_seek_key(scan, from) ? -1 : 0;
  while (0 == more && rows.size() < max_rows &&
         0 == (more = tbl_scannxt(scan, id, tuple))) {
    rows.push_back({id, std::string(tbl_scan_key(scan))});
  }
  tbl_scanend(scan);
  if (more < 0) {
    return -1;
  }
  deformed_t row(def.schema.size());
  for (const auto &[r, row_key] : rows) {
    int found;
    if (table->fresh) {
      found = sm2::rel_read(table->rel, row_key, tuple);
    } else {
      // Hold the row shared to the end of the batch: a writer
      // changes the row first, so it and the build never work on
      // one row at once (../INDEXBUILD.md §2). A row moved since the
      // scan is gone from its key; its mover made its entry.
      if (sm2::rel_lock(table->rel, row_key, sm1::SM_LOCKMODE_SH) != 0) {
        return -1;
      }
      found = sm2::rel_read_latest(table->rel, row_key, tuple);
      if (found < 0 && sm1::SM_ERR_MOVED == sm1::errnum()) {
        found = 1;
      }
    }
    if (found < 0) {
      return -1;
    }
    // Deleted or moved since the scan: nothing to cover.
    if (found == 1) {
      continue;
    }
    // Copy the tuple: the index calls below reuse session memory.
    std::string copy(tuple);
    if (sm2::tup_deform(def.desc, copy, row.d, {row.null.get(), row.n}) != 0) {
      return -1;
    }
    // A row a partial index does not take needs no entry.
    image_t values(row.row());
    entry_t key;
    if (fetch_for(table, x, values) != 0 ||
        make_entry(table, i, values.row(), key) != 0) {
      return -1;
    }
    if (!key.belongs || add_entry(table, i, key, values.row(), row_key) == 0) {
      continue;
    }
    if (sm1::errnum() != sm1::SM_ERR_DUPKEY) {
      return -1;
    }
    // An entry is there already. With the row's key in its key it
    // is this row's, made by a writer; without, it may be another's.
    bool has_null = false;
    for (bool n : key.null()) {
      has_null |= n;
    }
    if (!x.unique || has_null) {
      continue;
    }
    sm2::bound_t eq{key.d(), key.null(), true};
    sm2::index_scan_t *is = nullptr;
    if (use_index(table, i) != 0 ||
        sm2::idx_scan(table->indexes[i], &eq, &eq, is) != 0) {
      return -1;
    }
    uint64_t owner;
    bool cut, mine = false;
    std::string_view value;
    while (0 == (more = sm2::idx_scannxt(is, owner, cut, value))) {
      std::string_view row = sm2::idx_scan_row(is);
      // An empty key is a failed decode, its error set.
      if (row.empty()) {
        more = -1;
        break;
      }
      mine |= row == row_key;
    }
    sm2::idx_scanend(is);
    if (more < 0) {
      return -1;
    }
    if (!mine) {
      sm1::seterr(sm1::SM_ERR_DUPKEY, "index build: two rows of " + def.name +
                                          " have one key in " + x.name);
      // A row, for the host to show the key it holds.
      sm1::setdup({x.oid, row_key});
      return -1;
    }
  }
  done = rows.size() < max_rows;
  // The least key past the last row's.
  next = rows.empty() ? std::string(from) : rows.back().second + '\0';
  return 0;
}

/*
 * Ask the host's converter for a row's new value. Its type, a
 * std::function, cannot say noexcept: asked from here, one that
 * throws ends the process, where it would unwind through a rewrite.
 */
static int ask_converter(const column_conv_fn &fn,
                         std::span<const sm2::datum_t> values,
                         std::span<const bool> isnull, std::string &out,
                         bool &out_null) noexcept {
  return fn(values, isnull, out, out_null);
}

/*
 * Put conv's value of the row's column into row: the converter's
 * bytes, held in own, as a datum of the column's type in to.
 */
static int convert_value(const table_t *to, const column_conv_t &conv,
                         deformed_t &row, std::string &own) {
  std::span<const sm2::datum_t> values(row.d.data(), row.d.size());
  std::span<const bool> isnull(row.null.get(), row.n);
  bool out_null = false;
  own.clear();
  if (ask_converter(*conv.fn, values, isnull, own, out_null) != 0) {
    return -1;
  }
  const column_def_t &c = to->def->columns[conv.attnum];
  // Checked here, as a key column's null would fail its key's
  // encoding first, with another error.
  if (out_null && c.not_null) {
    return sm1::seterr(sm1::SM_ERR_NOTNULL, "rewrite: the converter gave " +
                                                c.name + ", NOT NULL, a null");
  }
  row.null[conv.attnum] = out_null;
  if (out_null) {
    row.d[conv.attnum] = 0;
    return 0;
  }
  // The bytes as sm2::datum_bytes gives them, as make_entry takes an
  // evaluator's.
  int32_t width = sm2::datum_width(c.type, c.typmod);
  if (own.empty() || (width > 0 && own.size() != static_cast<size_t>(width))) {
    return sm1::seterr(sm1::SM_ERR_INVALID,
                       "rewrite: the converter gave column " + c.name +
                           " a value of the wrong width");
  }
  if (c.type->byval) {
    row.d[conv.attnum] = 0;
    memcpy(&row.d[conv.attnum], own.data(), own.size());
  } else {
    row.d[conv.attnum] = sm2::datum_from_ptr(own.data());
  }
  return 0;
}

/*
 * Copy the rows of from into to, which is the same table on a new
 * store keyed anew, its values out of line fetched from from's
 * store, and its entries in every index to maintains
 * (../CLUSTER.md §8): a keyless row keeps its _id, a keyed row has
 * none, and the rows of a table that lost its primary key draw
 * theirs in key order (../ROWSTORE.md §2.6). With conv, each row's
 * value of its column is the converter's.
 */
static int copy_rows(table_t *from, table_t *to, const column_conv_t *conv) {
  const table_def_t &def = *from->def;
  std::vector<int32_t> all(def.schema.size());
  for (size_t i = 0; i < all.size(); i++) {
    all[i] = static_cast<int32_t>(i);
  }
  // In key order, one sorted run of the old store.
  scan_t *scan = nullptr;
  if (0 != tbl_scan_rows(from, scan)) {
    return -1;
  }
  std::unique_ptr<scan_t, void (*)(scan_t *)> guard(scan, tbl_scanend);
  // A column store table's rows go into row groups, as a bulk load's
  // do: whole ones, and the rest into the delta store
  // (../COLSTORE.md §14).
  std::unique_ptr<rg_build_t> rg;
  if (to->def->column_store) {
    rg.reset(new rg_build_t);
    rg_build_begin(*rg, to);
  }
  deformed_t row(def.schema.size());
  uint64_t id;
  // By ref: a row group's row may be too long for a tuple.
  pin_ref_t ref;
  int rc;
  while ((rc = tbl_scannxt(scan, id, ref)) == 0) {
    std::vector<std::string> own;
    uint64_t got;
    if (pin_deform(ref, 0, row.n, row.d, {row.null.get(), row.n}) != 0 ||
        tbl_fetch_cols(from, all, row.d, {row.null.get(), row.n}, own) != 0) {
      return -1;
    }
    std::string converted;
    if (conv && convert_value(to, *conv, row, converted) != 0) {
      return -1;
    }
    if (rg) {
      if (rg_build_add(*rg, id, row.d, {row.null.get(), row.n}) != 0 ||
          (rg_build_full(*rg) && rg_build_flush(*rg) != 0)) {
        return -1;
      }
      continue;
    }
    if (insert_row(to, row.d, {row.null.get(), row.n}, id, got) == 0) {
      continue;
    }
    if (sm1::errnum() != sm1::SM_ERR_DUPKEY) {
      return -1;
    }
    // The row, by its key in the old store, which still holds the
    // table, for the host to show the key it holds: in the index the
    // insert met the duplicate in, the primary key if it named none.
    uint64_t index = sm1::errdup().index;
    const index_def_t *pk = primary_of(*to->def);
    if (0 == index && pk) {
      index = pk->oid;
    }
    for (const index_def_t &x : to->def->indexes) {
      if (x.oid == index) {
        sm1::seterr(sm1::SM_ERR_DUPKEY, "rewrite: two rows of " + def.name +
                                            " have one key in " + x.name);
        sm1::setdup({index, std::string(tbl_scan_key(scan))});
      }
    }
    return -1;
  }
  if (rc != 1) {
    return -1;
  }
  // The rows past the last row group, for a later seal.
  if (rg) {
    col_delta_t &d = counts_here(to->session).inserts[to->def->oid];
    d.rows += rg->ids.size();
    d.bytes += rg->bytes;
    d.total += rg->bytes + rg->annexed;
    return rg_build_to_delta(*rg,
                             [&](uint64_t id, std::span<const sm2::datum_t> v,
                                 std::span<const bool> n) {
                               uint64_t got;
                               return insert_row(to, v, n, id, got);
                             });
  }
  return 0;
}

/* Rewrite the table into a new store, keyed as rec says; see internal.h. */
int rewrite_table(session_t *session, uint64_t oid, table_rec_t rec,
                  const column_conv_t *conv) {
  // Every other transaction out, to the end of this one: the rows
  // are read from one store and written to another.
  table_t *from = nullptr;
  if (tbl_open(session, oid, sm1::SM_LOCKMODE_EX, from) != 0) {
    return -1;
  }
  std::unique_ptr<table_t, void (*)(table_t *)> own_from(from, tbl_close);
  const uint64_t old_store = from->def->storeid;
  // A new store, temporary if the table is, and the definition
  // after over it, not yet the catalog's: a copy that fails leaves
  // the table as it was.
  std::shared_ptr<const table_def_t> def;
  collation_lookup_t lookup = [session](uint64_t c,
                                        const sm2::collation_t *&out) {
    return session_collation(session, c, out);
  };
  // Its rows chained, a temporary table's too (../ROWSTORE.md §3.5).
  // The running statement's mark is moved past the store's making,
  // so the copy below may write it (sm1::stmt_advance()).
  const bool temp = rec.nspoid == nsp_temp;
  if (sm1::mkstore(session->sm1, rec.storeid, temp, true) != 0 ||
      sm1::stmt_advance(session->sm1) != 0 ||
      build_table(lookup, oid, rec, def) != 0) {
    return -1;
  }
  std::unique_ptr<table_t, void (*)(table_t *)> to(new table_t, tbl_close);
  to->session = session;
  to->def = def;
  to->writable = true;
  to->exclusive = true;
  to->fresh = from->fresh;
  load_states(to.get());
  if (open_rels(to.get()) != 0) {
    return -1;
  }
  // Each tree, empty, in the new store, before the rows fill it.
  for (size_t i = 0; i < to->indexes.size(); i++) {
    if (use_index(to.get(), i) != 0 || sm2::idx_create(to->indexes[i]) != 0) {
      return -1;
    }
  }
  // The rows as they are now, as PostgreSQL's ATRewriteTable() reads
  // them at the latest snapshot: under the lock X no other transaction
  // writes them, and one committed since this transaction's snapshot
  // would otherwise be lost (../XCTMGR.md §5.5).
  if (sm1::view_latest(session->sm1, true) != 0) {
    return -1;
  }
  int copied = copy_rows(from, to.get(), conv);
  if (sm1::view_latest(session->sm1, false) != 0 || copied != 0 ||
      cat_put_table(session, oid, rec) != 0) {
    return -1;
  }
  // The old store goes at commit, with the rows and entries in it,
  // as a truncate's does (../CATALOG.md §8).
  return sm1::rmstore(session->sm1, old_store, true);
}

/* The value schema of one of the table's indexes; see sm3.h. */
std::span<const sm2::attribute_t> tbl_idx_value_schema(const table_t *table,
                                                       uint64_t index) {
  const table_def_t &def = *table->def;
  for (size_t i = 0; i < def.indexes.size(); i++) {
    if (def.indexes[i].oid == index) {
      return def.indexes[i].layout->value;
    }
  }
  return {};
}

/* The flags this level was built with; see sm3.h. */
const char *build_flags() {
#ifdef SM3_BUILD_FLAGS
  return SM3_BUILD_FLAGS;
#else
  return "unknown";
#endif
}

} // namespace sm3
