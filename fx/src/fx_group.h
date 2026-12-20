/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_group.h -- the hash table of the groups of an aggregation, in
 * memory (FX_DESIGN.md, "Groups"). Its design follows DuckDB's
 * GroupedAggregateHashTable: see fx_group.cc for what it keeps of it.
 */
#ifndef FX_GROUP_H
#define FX_GROUP_H

#include <memory>
#include <vector>

#include "fx_internal.h"

/* One key column of a batch: flat values, and flags or nullptr. */
struct fx_key_col_t {
  fx_type_t type;
  const void *values;
  const uint8_t *flags;
};

/*
 * The hash of the rows sel[0..m) of a batch by the key columns, of the
 * types, into out[0..m): the hash of the groups, and of a join's keys. A
 * null key has a hash of its own. A seed other than 0 is mixed into the
 * whole hash, so that each level of a spill hashes differently.
 */
void fx_hash_keys(const std::vector<fx_type_t> &types, const fx_key_col_t *keys,
                  const uint32_t *sel, uint32_t m, uint64_t seed,
                  uint64_t *out);

/*
 * The groups. A group is a row of bytes in a block that never moves:
 *
 *   [null bits][key values][pad to 8][hash, 8][a cell for each aggregate]
 *
 * The table is an array of 64-bit entries, 0 for empty: the upper 16 bits
 * are the salt, the upper bits of the hash, and the lower 48 the address
 * of the row. A probe that does not match in the salt does not read the
 * row.
 */
class fx_group_table_t {
public:
  /* Lay out the rows for the keys and aggregates; no memory yet. */
  void init(const std::vector<fx_type_t> &key_types, size_t aggs,
            uint64_t limit);

  /*
   * Find the group of each of the m rows sel[0..m) of the batch, and make
   * the groups that are new: addr[i] is the row of group of row sel[i].
   *
   * At the limit the table is full, and stays full: it makes no group
   * from then on. A row whose group is not in it gets no addr: its index
   * i is in miss[0..nmiss), in order. A group is thus wholly in the
   * table, or has no row in it. Returns 0, or -1 with the error set.
   */
  int find_or_create(const fx_key_col_t *keys, const uint32_t *sel, uint32_t m,
                     uint8_t **addr, uint32_t *miss, uint32_t &nmiss);

  /* Whether the table made no group for a row because of the limit. */
  bool full() const { return m_full; }

  /* The hash of row i of the last find_or_create's sel, seed in. */
  uint64_t hash(uint32_t i) const { return m_hash[i]; }

  /*
   * Mix a seed into the hash of every key. Seed 0 is the hash of the
   * first level. Call it before the first row.
   */
  void set_seed(uint64_t seed) { m_seed = seed; }

  /* Free the rows and the entries: the groups are gone. */
  void release();

  /* The number of groups. */
  uint64_t count() const { return m_count; }

  /* The bytes the blocks and the table take. */
  uint64_t bytes() const {
    return m_block_bytes * m_blocks.size() + m_entries.size() * 8;
  }

  /* The row of group g, in the order the groups were made. */
  const uint8_t *row_at(uint64_t g) const {
    return m_blocks[g / m_rows_per_block].get() +
           (g % m_rows_per_block) * m_row_w;
  }

  /* The cell of aggregate k in a row. */
  cell_t *cell(uint8_t *row, size_t k) const {
    return reinterpret_cast<cell_t *>(row + m_agg_off) + k;
  }
  const cell_t *cell(const uint8_t *row, size_t k) const {
    return reinterpret_cast<const cell_t *>(row + m_agg_off) + k;
  }

  /* Write key c of a row into out (its width), and set flag. */
  void read_key(const uint8_t *row, size_t c, uint8_t *out,
                uint8_t &flag) const;

private:
  int resize(uint64_t capacity);
  bool entries_fit(uint64_t capacity) const;
  int take_all(const uint32_t *sel, uint32_t m, uint32_t *miss,
               uint32_t &nmiss);
  uint8_t *new_row();
  void init_row(uint8_t *row, const fx_key_col_t *keys, uint32_t r,
                uint64_t hash) const;
  void hash_batch(const fx_key_col_t *keys, const uint32_t *sel, uint32_t m);
  uint32_t match(const fx_key_col_t *keys, const uint32_t *sel, uint32_t *list,
                 uint32_t n, uint8_t *const *addr, uint32_t *no_match) const;

  std::vector<fx_type_t> m_key_type;
  std::vector<uint32_t> m_key_w;   /* the width of each key's value */
  std::vector<uint32_t> m_key_off; /* its offset in a row */
  uint32_t m_hash_off = 0, m_agg_off = 0, m_row_w = 0;
  uint32_t m_rows_per_block = 0;
  uint64_t m_block_bytes = 0;
  uint64_t m_limit = 0;
  uint64_t m_seed = 0;
  bool m_full = false; /* a group was refused for the limit: it stays so */

  std::vector<std::unique_ptr<uint8_t[]>> m_blocks;
  uint32_t m_in_last = 0; /* the rows in the last block */
  uint64_t m_count = 0;
  std::vector<uint64_t> m_entries;
  uint64_t m_mask = 0;

  /* The scratch of one batch, a place for each of its rows. */
  std::vector<uint64_t> m_hash, m_salt, m_off;
  std::vector<uint32_t> m_empty, m_compare, m_no_match;
};

#endif /* FX_GROUP_H */
