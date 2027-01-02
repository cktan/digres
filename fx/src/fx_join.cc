/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_join.cc -- the hash join (JOIN_PLAN.md): the build side fills a table
 * in memory, the probe side is read once against it, and what does not fit
 * the memory limit goes to files, by partition, and is joined again, a
 * level deeper.
 *
 * The algorithm is that of the author's hop (src/hashjoin.c, github.com/
 * cktan/hop), which its author owns: two sides, 16 files for each by the
 * hash, a hit bit for the rows of a right or full join, and a child join
 * on each pair of files with a new seed. What it takes from DuckDB's
 * JoinHashTable (MIT licensed, as fx_group.cc says): the table is made
 * after the build side is in, to the size of its rows; a partition spills
 * whole; and a child takes as many partitions as fit the limit.
 *
 * A build row in memory is
 *
 *   [next row, 8][hash, 8][hit, 1 + 7 pad][the spill layout's bytes]
 *
 * in a block that never moves, so that a partition can be written to its
 * file as it is, from the layout's bytes on.
 */
#include <cassert>
#include <string.h>

#include <algorithm>
#include <memory>
#include <new>

#include "fx.h"
#include "fx_group.h"
#include "fx_internal.h"
#include "fx_spill.h"

namespace {

constexpr uint32_t ROW_HEAD = 24; /* next, hash, hit */
constexpr uint32_t HIT_OFF = 16;
constexpr uint64_t BLOCK_BYTES = 256 * 1024;
constexpr uint32_t NPART = FX_SPILL_FILES;
constexpr uint32_t PREFETCH_AHEAD = 12; /* rows, while the table is linked */

/* The slots of a table of n rows: a half more than the rows, up to a power
 * of 2, and at least 16. */
inline uint64_t table_entries(uint64_t n) {
  uint64_t e = 16;
  while (e < n + n / 2)
    e *= 2;
  return e;
}

/* The most rows that a table of e slots is for: one more row makes
 * table_entries() double. */
inline uint64_t table_rows(uint64_t e) { return (2 * e + 1) / 3; }

inline uint8_t *get_next(const uint8_t *row) {
  uint8_t *p;
  memcpy(&p, row, sizeof(p));
  return p;
}

inline void set_next(uint8_t *row, const uint8_t *next) {
  memcpy(row, &next, sizeof(next));
}

inline uint64_t get_hash(const uint8_t *row) {
  uint64_t h;
  memcpy(&h, row + 8, 8);
  return h;
}

/* One side's batch: the source's columns made flat, and their flags. */
struct side_t {
  const std::vector<fx_type_t> *types = nullptr;
  fx_batch_t batch;
  std::vector<std::vector<uint8_t>> flat; /* a dictionary column's rows */
  std::vector<const void *> vals;
  std::vector<const uint8_t *> flags;

  /* Set the types of the source's columns. */
  void init(const std::vector<fx_type_t> &t) {
    types = &t;
    flat.resize(t.size());
    vals.assign(t.size(), nullptr);
    flags.assign(t.size(), nullptr);
  }
};

/* Make the rows of a dictionary column flat from row r on, whose code is out
 * of range: a dead row's code may be, and gives zero bytes. It is apart, and
 * not inlined, to keep pull()'s loop as fast as with no dead row. */
[[gnu::noinline]] int gather_dead(uint32_t r, const ty_chunk_vec_t &vec,
                                  uint32_t w, const uint8_t *dead,
                                  uint8_t *flat) {
  const uint8_t *d = static_cast<const uint8_t *>(vec.values);
  for (; r < vec.n; ++r) {
    uint8_t *o = flat + static_cast<size_t>(r) * w;
    if (vec.codes[r] < vec.dict_n)
      memcpy(o, d + static_cast<size_t>(vec.codes[r]) * w, w);
    else if (dead && dead[r])
      memset(o, 0, w);
    else
      return fx_set_error(FX_ERR_INVALID, "a dictionary code is out of range");
  }
  return 0;
}

/* Read the next batch of src into s, unless the host stops the join, and make
 * its columns flat: 0, 1 at the end, or -1 with the error set. */
int pull(side_t &s, const fx_source_t &src, const fx_cancel_t &cancel) {
  if (0 != fx_check_cancel(cancel))
    return -1;
  const size_t nc = s.types->size();
  s.batch.cols.assign(nc, ty_chunk_vec_t{});
  s.batch.n = 0;
  s.batch.dead = nullptr;
  // A source that fails and sets nothing must not show an older error.
  fx_set_error(FX_OK, "no error");
  const int rc = src.next(src.ctx, FX_BATCH_MAX, s.batch);
  if (rc < 0 && FX_OK == fx_errnum())
    fx_set_error(FX_ERR_SOURCE, "the source failed");
  if (0 != rc)
    return rc;
  const uint32_t n = s.batch.n;
  if (0 == n || n > FX_BATCH_MAX || s.batch.cols.size() != nc)
    return fx_set_error(FX_ERR_INVALID, "the source gave a bad batch");
  for (size_t c = 0; c < nc; ++c) {
    const ty_chunk_vec_t &vec = s.batch.cols[c];
    if (vec.n != n || nullptr == vec.values)
      return fx_set_error(FX_ERR_INVALID, "a batch's column does not fit");
    s.flags[c] = vec.flags;
    if (0 == vec.dict_n) {
      s.vals[c] = vec.values;
      continue;
    }
    if (nullptr == vec.codes)
      return fx_set_error(FX_ERR_INVALID, "a dictionary has no codes");
    const uint32_t w = fx_type_width((*s.types)[c]);
    s.flat[c].resize(static_cast<size_t>(w) * n);
    const uint8_t *d = static_cast<const uint8_t *>(vec.values);
    for (uint32_t r = 0; r < n; ++r) {
      if (vec.codes[r] >= vec.dict_n) {
        if (0 != gather_dead(r, vec, w, s.batch.dead, s.flat[c].data()))
          return -1;
        break;
      }
      memcpy(s.flat[c].data() + static_cast<size_t>(r) * w,
             d + static_cast<size_t>(vec.codes[r]) * w, w);
    }
    s.vals[c] = s.flat[c].data();
  }
  return 0;
}

/* A source that reads some files, one after the other. It owns them. */
struct concat_t {
  std::shared_ptr<fx_spill_registry_t> reg;
  fx_spill_layout_t layout;
  std::vector<int> files;
  size_t next_file = 0;
  fx_source_t cur = {};
  bool open = false;

  /* Close the file being read, which deletes it, and delete the files not
   * opened. */
  ~concat_t() {
    if (open && cur.close)
      cur.close(cur.ctx);
    for (size_t i = next_file; i < files.size(); ++i)
      sm0::rfile_drop(reg->reg.get(), files[i]);
  }
};

/* The next batch: of the open file, or of the next one. */
int concat_next(void *ctx, uint32_t max_n, fx_batch_t &batch) {
  concat_t &c = *static_cast<concat_t *>(ctx);
  for (;;) {
    if (!c.open) {
      if (c.next_file == c.files.size())
        return 1;
      if (0 !=
          fx_spill_open_source(c.reg, c.layout, c.files[c.next_file++], c.cur))
        return -1;
      c.open = true;
    }
    const int rc = c.cur.next(c.cur.ctx, max_n, batch);
    if (1 != rc)
      return rc;
    c.cur.close(c.cur.ctx); /* the file is read: it is deleted */
    c.open = false;
  }
}

/* The source's close. */
void concat_close(void *ctx) { delete static_cast<concat_t *>(ctx); }

/* The rows of a hash partition of the build side, in memory. */
struct part_t {
  std::vector<std::unique_ptr<uint8_t[]>> blocks;
  uint64_t count = 0;
  uint32_t in_last = 0; /* the rows in the last block */
  bool spilled = false; /* its rows are in the file from now on */
};

} // namespace

struct fx_join_t {
  fx_join_plan_t plan;
  fx_source_t build_src = {}, probe_src = {};
  int level = 0;
  uint64_t seed = 0;
  bool outer_probe = false; /* a probe row with no match is given */
  bool outer_build = false; /* a build row with no match is given */
  bool probe_only = false;  /* the result has the probe columns only */
  /* The join of a hot key, which no split can make smaller: it keeps its
   * build rows in memory, past the limit. A semi or an anti join keeps one
   * for each key. */
  bool unbounded = false;
  std::vector<fx_type_t> key_types;
  fx_spill_layout_t blay, play;
  uint32_t brow_w = 0, rows_per_block = 0;
  uint64_t block_bytes = 0;

  part_t parts[NPART];
  uint64_t resident_bytes = 0, resident_rows = 0;
  uint64_t counted_rows = 0; /* the rows new_row() has counted a table for */
  uint64_t build_rows = 0;   /* every build row kept, in memory or in a file */
  std::vector<uint8_t *> entries;
  uint64_t mask = 0;

  /* The files of this join and its children, which share them: made at the
   * first eviction, and declared before the writers, which use them. */
  std::shared_ptr<fx_spill_registry_t> sp_reg;
  fx_spill_writer_t bw, pw;
  bool sp_started = false;

  /* One batch of each side, and what is made of it. */
  side_t bside, pside;
  std::vector<uint32_t> sel; /* the live rows */
  uint32_t nsel = 0;
  std::vector<uint64_t> hashes;
  std::vector<uint8_t> knull;         /* the row has a null key */
  std::vector<const uint8_t *> heads; /* the first row of each one's chain */

  /* What the key compare reads for each key, and the result's columns. */
  struct kinfo_t {
    const uint8_t *pv; /* the key values of the batch last prepared */
    uint32_t w;        /* the key's width */
    uint32_t boff;     /* its value in a build row */
    uint32_t bbyte;    /* its null bit in a build row: the byte, */
    uint8_t bmask;     /* and the mask */
  };
  std::vector<kinfo_t> kinfo;
  std::vector<uint32_t> ow;      /* the width of each result column */
  std::vector<uint8_t *> ov, of; /* its values, and flags: the buffers' data */
  std::vector<fx_key_col_t> kcols;

  enum phase_t { BUILD, PROBE, MISSES, CHILDREN, DONE } phase = BUILD;
  /* The place in the probe batch: a probe row can give more rows than a
   * result takes, so the walk of its chain waits where it is. */
  bool have_batch = false;
  uint32_t pk = 0;
  bool in_chain = false, matched = false;
  const uint8_t *cur = nullptr;
  /* The place in the build batch: a null-key build row of a right or full
   * join goes to the result as it is read, and the result may fill. */
  bool have_bbatch = false;
  uint32_t bk = 0;
  uint32_t miss_part = 0;
  uint64_t miss_row = 0;
  uint32_t next_bucket = 0;
  fx_join_t *child = nullptr;
  bool failed = false;  /* fx_join_next failed: only fx_join_close is allowed */
  fx_stats_t stats;     /* but for the spill's, which are in sp_reg */
  fx_as_source_t given; /* of fx_join_source */

  /* The result being made. */
  uint32_t out_n = 0;
  std::vector<fx_type_t> out_types;
  std::vector<std::vector<uint8_t>> out_values, out_flags;

  /* Free the child, and close the sources. */
  ~fx_join_t() {
    delete child;
    if (build_src.close)
      build_src.close(build_src.ctx);
    if (probe_src.close)
      probe_src.close(probe_src.ctx);
  }
};

namespace {

/* Check the plan's shape. Returns 0, or -1 with the error set. */
int check_join_plan(const fx_join_plan_t &p) {
  if (p.kind < FX_JOIN_INNER || p.kind > FX_JOIN_ANTI)
    return fx_set_error(FX_ERR_INVALID, "a join has an unknown kind");
  if (p.probe_keys.empty() || p.probe_keys.size() != p.build_keys.size())
    return fx_set_error(FX_ERR_INVALID, "a join has no keys, or its sides have "
                                        "a different number of them");
  if (p.probe_columns.empty() || p.build_columns.empty())
    return fx_set_error(FX_ERR_INVALID, "a join side has no columns");
  if (0 == p.memory_limit)
    return fx_set_error(FX_ERR_INVALID, "a join has a memory limit of 0");
  // A type with no width would give a row layout of nothing.
  for (const std::vector<fx_type_t> *side :
       {&p.probe_columns, &p.build_columns}) {
    for (fx_type_t type : *side) {
      if (0 == fx_type_width(type))
        return fx_set_error(FX_ERR_INVALID, "a column has an unknown type");
    }
  }
  for (size_t k = 0; k < p.probe_keys.size(); ++k) {
    const int32_t pc = p.probe_keys[k], bc = p.build_keys[k];
    if (pc < 0 || static_cast<size_t>(pc) >= p.probe_columns.size() || bc < 0 ||
        static_cast<size_t>(bc) >= p.build_columns.size())
      return fx_set_error(FX_ERR_INVALID, "a join key is a missing column");
    if (p.probe_columns[pc] != p.build_columns[bc])
      return fx_set_error(FX_ERR_INVALID,
                          "the keys of a join have different types");
    if (TY_EVAL_F32 == p.probe_columns[pc] ||
        TY_EVAL_F64 == p.probe_columns[pc])
      return fx_set_error(FX_ERR_UNSUPPORTED, "a join key of a float");
    if (TY_EVAL_D64 == p.probe_columns[pc] ||
        TY_EVAL_D128 == p.probe_columns[pc])
      return fx_set_error(FX_ERR_UNSUPPORTED, "a join key of a decimal");
  }
  const fx_spill_t &sp = p.spill;
  if (sp.dir.empty() &&
      (!sp.prefix.empty() || nullptr != sp.grow || nullptr != sp.gone))
    return fx_set_error(FX_ERR_INVALID, "a spill has hooks and no directory");
  return 0;
}

/* Whether the blocks in memory, extra_bytes more, and a table of the rows in
 * memory and one more, fit the limit. */
inline bool fits(const fx_join_t &j, uint64_t extra_bytes) {
  if (j.unbounded)
    return true;
  return j.resident_bytes + extra_bytes +
             8 * table_entries(j.resident_rows + 1) <=
         j.plan.memory_limit;
}

/* Hash the keys of the live rows of the batch of s: its rows sel, the
 * hashes, and which rows have a null key. */
void prepare(fx_join_t &j, const side_t &s, const std::vector<int32_t> &keys) {
  const uint32_t n = s.batch.n;
  uint32_t m = 0;
  for (uint32_t r = 0; r < n; ++r) {
    if (nullptr == s.batch.dead || 0 == s.batch.dead[r])
      j.sel[m++] = r;
  }
  j.nsel = m;
  bool any_flags = false;
  for (size_t k = 0; k < keys.size(); ++k) {
    j.kcols[k] = {j.key_types[k], s.vals[keys[k]], s.flags[keys[k]]};
    j.kinfo[k].pv = static_cast<const uint8_t *>(s.vals[keys[k]]);
    any_flags |= nullptr != s.flags[keys[k]];
  }
  fx_hash_keys(j.key_types, j.kcols.data(), j.sel.data(), m, j.seed,
               j.hashes.data());
  memset(j.knull.data(), 0, m);
  if (!any_flags)
    return;
  for (uint32_t i = 0; i < m; ++i) {
    for (size_t k = 0; k < keys.size(); ++k) {
      const uint8_t *f = s.flags[keys[k]];
      if (f && (f[j.sel[i]] & TY_VEC_SKIP))
        j.knull[i] = 1;
    }
  }
}

/* Make the files, and the writers of the two sides, at the first spill.
 * Returns 0, or -1: FX_ERR_LIMIT if the plan has no spill or no level is
 * left. */
int ensure_spill(fx_join_t &j) {
  if (j.sp_started)
    return 0;
  if (j.plan.spill.dir.empty())
    return fx_set_error(FX_ERR_LIMIT, "the join outgrew the memory limit");
  if (j.level >= fx_spill_levels)
    return fx_set_error(FX_ERR_LIMIT,
                        "the join's build rows do not split to fit the "
                        "memory limit");
  if (!j.sp_reg && 0 != fx_spill_registry_open(j.plan.spill, j.sp_reg))
    return -1;
  if (0 != j.bw.init(j.sp_reg, j.blay, j.level) ||
      0 != j.pw.init(j.sp_reg, j.play, j.level))
    return -1;
  j.sp_started = true;
  return 0;
}

/* Write the rows of partition b to its file, free them, and mark it
 * spilled. Returns 0, or -1 with the error set. */
int evict(fx_join_t &j, uint32_t b) {
  if (0 != ensure_spill(j))
    return -1;
  part_t &p = j.parts[b];
  for (size_t blk = 0; blk < p.blocks.size(); ++blk) {
    const uint32_t rows =
        blk + 1 < p.blocks.size() ? j.rows_per_block : p.in_last;
    for (uint32_t i = 0; i < rows; ++i) {
      const uint8_t *row =
          p.blocks[blk].get() + static_cast<size_t>(i) * j.brow_w;
      if (0 != j.bw.put_row(b, row + ROW_HEAD))
        return -1;
    }
  }
  j.resident_bytes -= p.blocks.size() * j.block_bytes;
  j.resident_rows -= p.count;
  p.blocks.clear();
  p.count = 0;
  p.in_last = 0;
  p.spilled = true;
  return fx_check_cancel(j.plan.cancel);
}

/* The resident partition with the most rows, or -1 if none has. */
int largest_resident(const fx_join_t &j) {
  int best = -1;
  for (uint32_t b = 0; b < NPART; ++b) {
    if (!j.parts[b].spilled && j.parts[b].count > 0 &&
        (best < 0 || j.parts[b].count > j.parts[best].count))
      best = static_cast<int>(b);
  }
  return best;
}

/* Put the build row r of the batch, which has a null key, into the result
 * with a null for each probe column. Returns false, with nothing put, if
 * the result is full. */
bool give_null_key_row(fx_join_t &j, uint32_t r);

/* Whether the w bytes at a and b are equal, for the widths of a value. */
inline bool same_value(const uint8_t *a, const uint8_t *b, uint32_t w) {
  switch (w) {
  case 1:
    return *a == *b;
  case 2: {
    uint16_t x, y;
    memcpy(&x, a, 2);
    memcpy(&y, b, 2);
    return x == y;
  }
  case 4: {
    uint32_t x, y;
    memcpy(&x, a, 4);
    memcpy(&y, b, 4);
    return x == y;
  }
  default: {
    uint64_t x, y;
    memcpy(&x, a, 8);
    memcpy(&y, b, 8);
    return x == y;
  }
  }
}

/* Whether the keys of a build row in memory and of row r of the batch last
 * prepared, a probe row or a build row, are equal. The batch's keys are not
 * null; a null key of the build row never matches. */
inline bool keys_equal(const fx_join_t &j, const uint8_t *row, uint32_t r) {
  for (const fx_join_t::kinfo_t &ki : j.kinfo) {
    if (row[ki.bbyte] & ki.bmask)
      return false;
    if (!same_value(row + ki.boff, ki.pv + static_cast<size_t>(r) * ki.w, ki.w))
      return false;
  }
  return true;
}

/* Whether two build rows in memory, with no null key, have the same keys. */
inline bool same_keys(const fx_join_t &j, const uint8_t *a, const uint8_t *b) {
  for (const fx_join_t::kinfo_t &ki : j.kinfo) {
    if (!same_value(a + ki.boff, b + ki.boff, ki.w))
      return false;
  }
  return true;
}

/*
 * Keep the first row of each key of the resident partition b, for a semi or
 * an anti join, which look for one match.
 * 1. Make a table for the rows of the partition.
 * 2. Look for the keys of each row in it. If they are not there, move the row
 *    down to the next free place, and link it.
 * 3. Free the blocks past the last row kept.
 */
void drop_repeats(fx_join_t &j, uint32_t b) {
  part_t &p = j.parts[b];
  // 1. fits() counts a table of all the rows in memory: this one is smaller.
  j.entries.assign(table_entries(p.count), nullptr);
  const uint64_t mask = j.entries.size() - 1;
  const auto row_at = [&](uint64_t i) {
    return p.blocks[i / j.rows_per_block].get() +
           (i % j.rows_per_block) * j.brow_w;
  };
  // 2.
  uint64_t kept = 0;
  for (uint64_t i = 0; i < p.count; ++i) {
    const uint8_t *row = row_at(i);
    const uint64_t h = get_hash(row);
    uint8_t *&head = j.entries[h & mask];
    const uint8_t *r = head;
    while (nullptr != r && !(get_hash(r) == h && same_keys(j, r, row)))
      r = get_next(r);
    if (nullptr != r)
      continue;
    uint8_t *to = row_at(kept++);
    if (to != row)
      memcpy(to, row, j.brow_w);
    set_next(to, head);
    head = to;
  }
  // 3.
  const uint64_t blocks = (kept + j.rows_per_block - 1) / j.rows_per_block;
  j.resident_bytes -= (p.blocks.size() - blocks) * j.block_bytes;
  j.resident_rows -= p.count - kept;
  j.build_rows -= p.count - kept;
  p.blocks.resize(blocks);
  p.in_last = static_cast<uint32_t>(kept - (blocks - 1) * j.rows_per_block);
  p.count = kept;
  // The rows will move, or go. fits() does not count a table kept for them.
  std::vector<uint8_t *>().swap(j.entries);
}

/* Make room in memory for a row of partition b: evict the largest partition,
 * or b if none has a row. A semi or an anti join first drops the rows of
 * repeated keys of the largest. If half of its rows go, it stays: each such
 * pass is paid for by the rows that go. Returns 0, or -1 with the error
 * set. */
int make_room(fx_join_t &j, uint32_t b) {
  const int v = largest_resident(j);
  if (v < 0)
    return evict(j, b);
  if (j.probe_only) {
    const uint64_t had = j.parts[v].count;
    drop_repeats(j, v);
    if (j.parts[v].count <= had / 2)
      return fx_check_cancel(j.plan.cancel);
  }
  return evict(j, v);
}

/*
 * The place of a new row in partition b: nullptr, with no error set, if the
 * partition is spilled by the room this takes. Returns 0, or -1.
 * 1. If the last block has room, and the table counted is for one row more,
 *    nothing grows: go to step 4.
 * 2. Evict until a new block, if one is needed, and the table of one row more
 *    fit the limit. An eviction can leave room in the last block, or spill b.
 * 3. Note the rows that this table is for, and make the block.
 * 4. Take the next place in the last block.
 */
int new_row(fx_join_t &j, uint32_t b, uint8_t *&row) {
  part_t &p = j.parts[b];
  row = nullptr;
  const auto is_full = [&] {
    return p.blocks.empty() || p.in_last == j.rows_per_block;
  };
  // 1.
  if (is_full() || j.resident_rows >= j.counted_rows) {
    // 2.
    while (!fits(j, is_full() ? j.block_bytes : 0)) {
      if (0 != make_room(j, b))
        return -1;
      if (p.spilled)
        return 0;
    }
    // 3.
    j.counted_rows = table_rows(table_entries(j.resident_rows + 1));
    if (is_full()) {
      std::unique_ptr<uint8_t[]> block(new uint8_t[j.block_bytes]);
      p.blocks.push_back(std::move(block));
      p.in_last = 0;
      j.resident_bytes += j.block_bytes;
    }
  }
  // 4.
  row = p.blocks.back().get() + static_cast<size_t>(p.in_last) * j.brow_w;
  ++p.in_last;
  ++p.count;
  ++j.resident_rows;
  return 0;
}

/* Make the table of the rows in memory, of the size for them, and link each
 * row to the head of its slot. Returns 0, or -1 if the host stops the join. */
int link_rows(fx_join_t &j) {
  j.entries.assign(table_entries(j.resident_rows), nullptr);
  j.mask = j.entries.size() - 1;
  for (part_t &p : j.parts) {
    for (size_t blk = 0; blk < p.blocks.size(); ++blk) {
      if (0 != fx_check_cancel(j.plan.cancel))
        return -1;
      const uint32_t rows =
          blk + 1 < p.blocks.size() ? j.rows_per_block : p.in_last;
      for (uint32_t i = 0; i < rows; ++i) {
        uint8_t *row = p.blocks[blk].get() + static_cast<size_t>(i) * j.brow_w;
        // The slots are in no order: ask for one a few rows ahead.
        if (i + PREFETCH_AHEAD < rows)
          __builtin_prefetch(
              &j.entries[get_hash(row + PREFETCH_AHEAD * j.brow_w) & j.mask]);
        uint8_t *&head = j.entries[get_hash(row) & j.mask];
        set_next(row, head);
        head = row;
      }
    }
  }
  return 0;
}

/* Whether a row in the table has the keys of the row r of the build batch,
 * whose hash is h. */
bool has_keys(const fx_join_t &j, uint64_t h, uint32_t r) {
  if (j.entries.empty())
    return false;
  for (const uint8_t *row = j.entries[h & j.mask]; nullptr != row;
       row = get_next(row)) {
    if (get_hash(row) == h && keys_equal(j, row, r))
      return true;
  }
  return false;
}

/* Put a new row, whose hash is h, into the table while the build side is
 * read. The table is made again when the rows outgrow it. Returns 0, or -1 if
 * the host stops the join. */
int link_row(fx_join_t &j, uint8_t *row, uint64_t h) {
  if (j.entries.size() < table_entries(j.resident_rows))
    return link_rows(j);
  uint8_t *&head = j.entries[h & j.mask];
  set_next(row, head);
  head = row;
  return 0;
}

/* Read the whole build side: the rows into their partitions, evicting as
 * the limit says. A right or full join gives a row with a null key to the
 * result at once: it matches nothing, so it needs no place in a partition.
 * The join of a hot key keeps the first row of each key if it is a semi or an
 * anti join, which look for one match: it then stays near the limit.
 * Returns 0, 1 if the result is full and the call is to be made again
 * after it goes, or -1 with the error set. */
int build_all(fx_join_t &j) {
  const bool first_only = j.unbounded && j.probe_only;
  for (;;) {
    if (!j.have_bbatch) {
      const int rc = pull(j.bside, j.build_src, j.plan.cancel);
      if (rc < 0)
        return -1;
      if (rc > 0)
        break;
      prepare(j, j.bside, j.plan.build_keys);
      j.stats.build_rows += j.nsel;
      j.bk = 0;
      j.have_bbatch = true;
    }
    for (; j.bk < j.nsel; ++j.bk) {
      const uint32_t i = j.bk;
      // A row with a null key matches nothing: only a right or full join
      // gives it, and it gives it here, with no place kept for it.
      if (j.knull[i]) {
        if (j.outer_build && !give_null_key_row(j, j.sel[i]))
          return 1;
        continue;
      }
      const uint64_t h = j.hashes[i];
      const uint32_t b = fx_spill_bucket(h);
      const uint32_t r = j.sel[i];
      if (first_only && has_keys(j, h, r))
        continue;
      ++j.build_rows;
      uint8_t *row = nullptr;
      if (!j.parts[b].spilled && 0 != new_row(j, b, row))
        return -1;
      if (nullptr == row) {
        if (0 != j.bw.put(b, j.bside.vals.data(), j.bside.flags.data(), r))
          return -1;
        continue;
      }
      set_next(row, nullptr);
      memcpy(row + 8, &h, 8);
      row[HIT_OFF] = 0;
      j.blay.pack(j.bside.vals.data(), j.bside.flags.data(), r, row + ROW_HEAD);
      if (first_only && 0 != link_row(j, row, h))
        return -1;
    }
    j.have_bbatch = false;
  }
  if (j.sp_started && 0 != j.bw.finish())
    return -1;
  // The table has the size of the rows in memory (DuckDB's finalize): one
  // pass links them.
  return j.resident_rows > 0 ? link_rows(j) : 0;
}

/* Put the columns of the probe row r into the result. */
inline void put_probe(fx_join_t &j, uint32_t r) {
  const side_t &s = j.pside;
  const size_t n = s.vals.size();
  for (size_t c = 0; c < n; ++c) {
    const uint32_t w = j.ow[c];
    memcpy(j.ov[c] + static_cast<size_t>(j.out_n) * w,
           static_cast<const uint8_t *>(s.vals[c]) + static_cast<size_t>(r) * w,
           w);
    j.of[c][j.out_n] =
        s.flags[c] && (s.flags[c][r] & TY_VEC_SKIP) ? TY_VEC_NULL : 0;
  }
}

/* Put a null for each probe column into the result. */
inline void put_probe_null(fx_join_t &j) {
  for (size_t c = 0; c < j.pside.vals.size(); ++c) {
    memset(j.ov[c] + static_cast<size_t>(j.out_n) * j.ow[c], 0, j.ow[c]);
    j.of[c][j.out_n] = TY_VEC_NULL;
  }
}

/* Put the build columns of a row in memory into the result, or a null for
 * each if row is nullptr. */
inline void put_build(fx_join_t &j, const uint8_t *row) {
  const size_t np = j.pside.vals.size();
  const size_t nb = j.plan.build_columns.size();
  for (size_t c = 0; c < nb; ++c) {
    const uint32_t w = j.ow[np + c];
    uint8_t *dst = j.ov[np + c] + static_cast<size_t>(j.out_n) * w;
    const bool null =
        nullptr == row || ((row[ROW_HEAD + (c >> 3)] >> (c & 7)) & 1);
    if (null) {
      memset(dst, 0, w);
      j.of[np + c][j.out_n] = TY_VEC_NULL;
    } else {
      memcpy(dst, row + ROW_HEAD + j.blay.off[c], w);
      j.of[np + c][j.out_n] = 0;
    }
  }
}

/*
 * Find the first row of the chain of each live probe row of the batch. A
 * row's slot and then its first row are each a cache miss, so they are asked
 * for a batch at a time, as DuckDB's probe does: the misses of the batch are
 * then in flight together.
 */
void find_heads(fx_join_t &j) {
  if (j.entries.empty())
    return;
  for (uint32_t i = 0; i < j.nsel; ++i)
    __builtin_prefetch(&j.entries[j.hashes[i] & j.mask]);
  for (uint32_t i = 0; i < j.nsel; ++i) {
    j.heads[i] = j.entries[j.hashes[i] & j.mask];
    if (j.heads[i])
      __builtin_prefetch(j.heads[i]);
  }
}

/* Whether the result has no room for one more row. */
inline bool out_full(const fx_join_t &j) { return j.out_n == FX_BATCH_MAX; }

/* Put the build row r of the batch, which has a null key, into the result:
 * see the declaration. */
bool give_null_key_row(fx_join_t &j, uint32_t r) {
  if (out_full(j))
    return false;
  put_probe_null(j);
  const side_t &s = j.bside;
  const size_t np = j.pside.vals.size();
  for (size_t c = 0; c < j.plan.build_columns.size(); ++c) {
    const uint32_t w = j.ow[np + c];
    uint8_t *dst = j.ov[np + c] + static_cast<size_t>(j.out_n) * w;
    if (s.flags[c] && (s.flags[c][r] & TY_VEC_SKIP)) {
      memset(dst, 0, w);
      j.of[np + c][j.out_n] = TY_VEC_NULL;
    } else {
      memcpy(dst,
             static_cast<const uint8_t *>(s.vals[c]) +
                 static_cast<size_t>(r) * w,
             w);
      j.of[np + c][j.out_n] = 0;
    }
  }
  ++j.out_n;
  return true;
}

/* Join the rows of the probe batch from pk on, until the batch ends or the
 * result is full. Returns 0, or -1 with the error set. */
int probe_batch(fx_join_t &j) {
  const fx_join_kind_t kind = j.plan.kind;
  while (j.pk < j.nsel) {
    const uint32_t k = j.pk;
    const uint32_t r = j.sel[k];
    const uint64_t h = j.hashes[k];
    if (!j.in_chain) {
      if (j.knull[k]) {
        // Nothing matches a null key.
        if (j.outer_probe || FX_JOIN_ANTI == kind) {
          if (out_full(j))
            return 0;
          put_probe(j, r);
          if (!j.probe_only)
            put_build(j, nullptr);
          ++j.out_n;
        }
        ++j.pk;
        continue;
      }
      const uint32_t b = fx_spill_bucket(h);
      if (j.parts[b].spilled) {
        // Its build rows are in a file: so is this row, until the child.
        if (0 != j.pw.put(b, j.pside.vals.data(), j.pside.flags.data(), r))
          return -1;
        ++j.pk;
        continue;
      }
      j.cur = j.entries.empty() ? nullptr : j.heads[k];
      j.matched = false;
      j.in_chain = true;
    }
    // Walk the chain of the slot.
    while (nullptr != j.cur) {
      const uint8_t *row = j.cur;
      if (get_hash(row) == h && keys_equal(j, row, r)) {
        j.matched = true;
        if (j.outer_build)
          const_cast<uint8_t *>(row)[HIT_OFF] = 1;
        if (FX_JOIN_SEMI == kind || FX_JOIN_ANTI == kind) {
          j.cur = nullptr; /* one match is all they need */
          break;
        }
        if (out_full(j))
          return 0; /* the row is looked at again, after the result goes */
        put_probe(j, r);
        put_build(j, row);
        ++j.out_n;
      }
      j.cur = get_next(row);
    }
    // The end of the chain: the row that had a match or not.
    const bool give =
        (FX_JOIN_SEMI == kind && j.matched) ||
        (FX_JOIN_ANTI == kind && !j.matched) ||
        (!j.matched && (FX_JOIN_LEFT == kind || FX_JOIN_FULL == kind));
    if (give) {
      if (out_full(j))
        return 0;
      put_probe(j, r);
      if (!j.probe_only)
        put_build(j, nullptr);
      ++j.out_n;
    }
    j.in_chain = false;
    ++j.pk;
  }
  return 0;
}

/* Free the build rows and the table. */
void free_table(fx_join_t &j) {
  std::vector<uint8_t *>().swap(j.entries);
  for (part_t &p : j.parts) {
    p.blocks.clear();
    p.count = 0;
  }
  j.resident_bytes = 0;
  j.resident_rows = 0;
}

/* Give the build rows in memory that no probe row matched, for a right or
 * full join, until the result is full. Returns 0, or -1 if the host stops the
 * join. */
int give_misses(fx_join_t &j) {
  for (; j.miss_part < NPART; ++j.miss_part, j.miss_row = 0) {
    const part_t &p = j.parts[j.miss_part];
    for (; j.miss_row < p.count; ++j.miss_row) {
      if (0 == j.miss_row % j.rows_per_block &&
          0 != fx_check_cancel(j.plan.cancel))
        return -1;
      const uint8_t *row = p.blocks[j.miss_row / j.rows_per_block].get() +
                           (j.miss_row % j.rows_per_block) * j.brow_w;
      if (row[HIT_OFF])
        continue;
      if (out_full(j))
        return 0;
      put_probe_null(j);
      put_build(j, row);
      ++j.out_n;
    }
  }
  return 0;
}

/* The result of what has been made: n rows, from the buffers. */
void give(const fx_join_t &j, fx_result_t &r) {
  r.n = j.out_n;
  r.cols.resize(j.out_types.size());
  for (size_t c = 0; c < j.out_types.size(); ++c)
    r.cols[c] = {j.out_types[c], j.out_values[c].data(), j.out_flags[c].data()};
}

/* Set up a join of a plan: the layouts and the buffers. Returns 0, or -1. */
int setup(fx_join_t &j) {
  const fx_join_plan_t &p = j.plan;
  j.outer_probe = FX_JOIN_LEFT == p.kind || FX_JOIN_FULL == p.kind;
  j.outer_build = FX_JOIN_RIGHT == p.kind || FX_JOIN_FULL == p.kind;
  j.probe_only = FX_JOIN_SEMI == p.kind || FX_JOIN_ANTI == p.kind;
  j.seed = fx_spill_seed(j.level);
  for (int32_t c : p.probe_keys)
    j.key_types.push_back(p.probe_columns[c]);
  j.blay.init(p.build_columns);
  j.play.init(p.probe_columns);
  j.brow_w = (ROW_HEAD + j.blay.width + 7) & ~7u;
  // A block is a sixty-fourth of the limit, at most 256 KB, so that the 16
  // partitions' last blocks, partly full, take a quarter of the limit at
  // most. A limit under a few rows a partition makes blocks of one row.
  uint64_t bytes = std::min<uint64_t>(BLOCK_BYTES, p.memory_limit / 64);
  j.rows_per_block =
      static_cast<uint32_t>(std::max<uint64_t>(1, bytes / j.brow_w));
  j.block_bytes = static_cast<uint64_t>(j.rows_per_block) * j.brow_w;
  j.sel.resize(FX_BATCH_MAX);
  j.hashes.resize(FX_BATCH_MAX);
  j.knull.resize(FX_BATCH_MAX);
  j.heads.resize(FX_BATCH_MAX);
  for (size_t k = 0; k < p.probe_keys.size(); ++k) {
    const int32_t bc = p.build_keys[k];
    j.kinfo.push_back({nullptr, fx_type_width(j.key_types[k]),
                       ROW_HEAD + j.blay.off[bc],
                       ROW_HEAD + static_cast<uint32_t>(bc >> 3),
                       static_cast<uint8_t>(1u << (bc & 7))});
  }
  j.kcols.resize(p.probe_keys.size());
  j.bside.init(p.build_columns);
  j.pside.init(p.probe_columns);
  j.out_types = p.probe_columns;
  if (!j.probe_only)
    j.out_types.insert(j.out_types.end(), p.build_columns.begin(),
                       p.build_columns.end());
  for (fx_type_t t : j.out_types) {
    j.out_values.emplace_back(static_cast<size_t>(fx_type_width(t)) *
                              FX_BATCH_MAX);
    j.out_flags.emplace_back(FX_BATCH_MAX);
    j.ow.push_back(fx_type_width(t));
    j.ov.push_back(j.out_values.back().data());
    j.of.push_back(j.out_flags.back().data());
  }
  return 0;
}

/* Make a join at a level, over the sources, with the files of its parent if
 * it has some. Whatever the outcome the sources are the join's, or closed.
 * unbounded: this is the join of a hot key, which keeps its rows in memory.
 * Returns 0, or -1 with the error set. */
int open_level(const fx_join_plan_t &plan, const fx_source_t &build,
               const fx_source_t &probe, int level,
               const std::shared_ptr<fx_spill_registry_t> &reg, bool unbounded,
               fx_join_t *&out) {
  std::unique_ptr<fx_join_t> j;
  try {
    j.reset(new fx_join_t);
  } catch (const std::bad_alloc &) {
    if (build.close)
      build.close(build.ctx);
    if (probe.close)
      probe.close(probe.ctx);
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  }
  // From here the join's destructor closes the sources.
  j->build_src = build;
  j->probe_src = probe;
  try {
    j->plan = plan;
    j->level = level;
    j->sp_reg = reg;
    j->unbounded = unbounded;
    if (0 != setup(*j))
      return -1;
  } catch (const std::bad_alloc &) {
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  }
  out = j.release();
  return 0;
}

/* The bytes of a table of n build rows and the rows. */
inline bool group_fits(const fx_join_t &j, uint64_t n) {
  return n * j.brow_w + 8 * table_entries(n) <= j.plan.memory_limit;
}

/* Make the state of a source of the files of the buckets, or of none. */
std::unique_ptr<concat_t>
files_source(const std::shared_ptr<fx_spill_registry_t> &reg,
             const fx_spill_layout_t &layout, std::vector<int> files) {
  auto c = std::make_unique<concat_t>();
  c->reg = reg;
  c->layout = layout;
  c->files = std::move(files);
  return c;
}

/* Open a child on the next spilled partitions that have something to join.
 * Returns 0, 1 if no partition is left, or -1 with the error set. */
int open_next_child(fx_join_t &j) {
  const fx_join_kind_t kind = j.plan.kind;
  while (j.next_bucket < NPART) {
    // A round takes the partitions in order, as long as their build rows
    // and the table of them fit the limit (DuckDB's PrepareExternalFinalize).
    std::vector<uint32_t> group;
    uint64_t rows = 0;
    uint32_t b = j.next_bucket;
    for (; b < NPART; ++b) {
      if (!j.parts[b].spilled)
        continue;
      const uint64_t n = j.bw.rows_in(b);
      if (!group.empty() && !group_fits(j, rows + n))
        break;
      group.push_back(b);
      rows += n;
    }
    j.next_bucket = b;
    if (group.empty())
      break;
    std::vector<int> bfiles, pfiles;
    for (uint32_t g : group) {
      if (j.bw.has(g))
        bfiles.push_back(j.bw.take(g));
      if (j.pw.has(g))
        pfiles.push_back(j.pw.take(g));
    }
    const bool build_empty = bfiles.empty(), probe_empty = pfiles.empty();
    // A probe row is spilled only to a partition that has build rows.
    assert(!build_empty || probe_empty);
    // What a pair of files with a side empty can give.
    const bool run = (!build_empty && !probe_empty) ||
                     (probe_empty && !build_empty &&
                      (FX_JOIN_RIGHT == kind || FX_JOIN_FULL == kind));
    if (!run) {
      // Nothing reads the files: delete them now, and not with the level, so
      // that they leave the disk and temp_file_limit's count.
      for (int f : bfiles)
        sm0::rfile_drop(j.sp_reg->reg.get(), f);
      for (int f : pfiles)
        sm0::rfile_drop(j.sp_reg->reg.get(), f);
      continue;
    }
    // A hot key does not split: a partition that is all of the build rows, one
    // level or more down, would only meet itself again. Its join keeps the
    // rows in memory, past the limit, as PostgreSQL's hash join does.
    // A semi or an anti join keeps one row for each key (build_all()).
    // group_fits() does not decide this: new_row() counts whole blocks, so
    // rows that pass group_fits() can still be evicted.
    const bool hot = 1 == group.size() && rows == j.build_rows && j.level >= 1;
    // Both are made before the child takes them, as the second may fail.
    auto bc = files_source(j.sp_reg, j.blay, std::move(bfiles));
    auto pc = files_source(j.sp_reg, j.play, std::move(pfiles));
    const fx_source_t bsrc = {concat_next, concat_close, bc.release()};
    const fx_source_t psrc = {concat_next, concat_close, pc.release()};
    if (0 !=
        open_level(j.plan, bsrc, psrc, j.level + 1, j.sp_reg, hot, j.child))
      return -1;
    return 0;
  }
  return 1;
}

/* The next batch of results of a join: see fx_join_next. */
int join_next(fx_join_t &j, fx_result_t &r) {
  j.out_n = 0;
  for (;;) {
    switch (j.phase) {
    case fx_join_t::BUILD: {
      const int rc = build_all(j);
      if (rc < 0)
        return -1;
      if (rc > 0) {
        give(j, r);
        return 0;
      }
      // With no build row kept, an inner, a right and a semi join have no
      // row left to give: the probe side is not read.
      j.phase =
          0 == j.build_rows && !j.outer_probe && FX_JOIN_ANTI != j.plan.kind
              ? fx_join_t::CHILDREN
              : fx_join_t::PROBE;
      break;
    }
    case fx_join_t::PROBE: {
      if (!j.have_batch) {
        const int rc = pull(j.pside, j.probe_src, j.plan.cancel);
        if (rc < 0)
          return -1;
        if (rc > 0) {
          // The probe side is read: the files of its rows are closed.
          if (j.sp_started && 0 != j.pw.finish())
            return -1;
          j.phase = j.outer_build ? fx_join_t::MISSES : fx_join_t::CHILDREN;
          if (!j.outer_build)
            free_table(j);
          break;
        }
        prepare(j, j.pside, j.plan.probe_keys);
        j.stats.rows_in += j.nsel;
        find_heads(j);
        j.have_batch = true;
        j.pk = 0;
      }
      if (0 != probe_batch(j))
        return -1;
      if (j.pk == j.nsel)
        j.have_batch = false;
      if (out_full(j)) {
        give(j, r);
        return 0;
      }
      break;
    }
    case fx_join_t::MISSES:
      if (0 != give_misses(j))
        return -1;
      if (out_full(j)) {
        give(j, r);
        return 0;
      }
      free_table(j);
      j.phase = fx_join_t::CHILDREN;
      break;
    case fx_join_t::CHILDREN: {
      if (j.out_n > 0) {
        give(j, r);
        return 0;
      }
      if (!j.child) {
        const int rc = j.sp_started ? open_next_child(j) : 1;
        if (rc < 0)
          return -1;
        if (rc > 0) {
          j.phase = fx_join_t::DONE;
          break;
        }
      }
      const int rc = join_next(*j.child, r);
      if (rc <= 0)
        return rc;
      delete j.child; /* its files are deleted with it */
      j.child = nullptr;
      break;
    }
    case fx_join_t::DONE:
      return 1;
    }
  }
}

} // namespace

int fx_join_open(const fx_join_plan_t &plan, const fx_source_t &build,
                 const fx_source_t &probe, fx_join_t *&out) {
  try {
    if (0 != check_join_plan(plan)) {
      if (build.close)
        build.close(build.ctx);
      if (probe.close)
        probe.close(probe.ctx);
      return -1;
    }
    return open_level(plan, build, probe, 0, nullptr, false, out);
  } catch (const std::bad_alloc &) {
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  } catch (...) {
    return fx_set_error(FX_ERR_INTERNAL, "an exception inside fx");
  }
}

int fx_join_next(fx_join_t *join, fx_result_t &r) {
  if (nullptr == join || join->failed)
    return fx_set_error(FX_ERR_INVALID, "a join that failed or is gone");
  try {
    const int rc = join_next(*join, r);
    if (rc < 0)
      join->failed = true;
    if (0 == rc)
      join->stats.rows_out += r.n;
    return rc;
  } catch (const std::bad_alloc &) {
    join->failed = true;
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  } catch (...) {
    join->failed = true;
    return fx_set_error(FX_ERR_INTERNAL, "an exception inside fx");
  }
}

void fx_join_close(fx_join_t *join) { delete join; }

void fx_join_stats(const fx_join_t *join, fx_stats_t &out) {
  out = {};
  if (nullptr == join)
    return;
  out = join->stats;
  fx_spill_stats(join->sp_reg.get(), out);
}

/* The next of the source of a join: its next batch of rows. */
static int join_source_next(void *ctx, uint32_t max_n, fx_batch_t &batch) {
  auto *j = static_cast<fx_join_t *>(ctx);
  const int rc = fx_join_next(j, j->given.result);
  return 0 != rc ? rc : fx_batch_of_result(j->given.result, max_n, batch);
}

/* The close of the source of a join: keep its counts, and close it. */
static void join_source_close(void *ctx) {
  auto *j = static_cast<fx_join_t *>(ctx);
  if (nullptr != j->given.stats)
    fx_join_stats(j, *j->given.stats);
  fx_join_close(j);
}

/* A source of a join's rows. */
fx_source_t fx_join_source(fx_join_t *join, fx_stats_t *stats) {
  join->given.stats = stats;
  return {join_source_next, join_source_close, join};
}

int fx_join_result_types(const fx_join_plan_t &plan,
                         std::vector<fx_type_t> &out) {
  try {
    if (0 != check_join_plan(plan))
      return -1;
    std::vector<fx_type_t> types = plan.probe_columns;
    if (FX_JOIN_SEMI != plan.kind && FX_JOIN_ANTI != plan.kind)
      types.insert(types.end(), plan.build_columns.begin(),
                   plan.build_columns.end());
    out = std::move(types);
    return 0;
  } catch (const std::bad_alloc &) {
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  } catch (...) {
    return fx_set_error(FX_ERR_INTERNAL, "an exception inside fx");
  }
}
