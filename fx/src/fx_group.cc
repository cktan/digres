/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_group.cc -- the hash table of groups. It follows the design of
 * DuckDB's GroupedAggregateHashTable (src/execution/aggregate_hashtable.cpp
 * and src/include/duckdb/execution/ht_entry.hpp, v2.0.1), and uses its
 * hash function (src/include/duckdb/common/types/hash.hpp and
 * src/common/vector_operations/vector_hash.cpp), whose constants are
 * copied. DuckDB is MIT licensed:
 *
 *   Copyright 2018-2026 Stichting DuckDB Foundation
 *
 * What is kept of DuckDB's:
 *   - an entry of 64 bits: a 16-bit salt over a 48-bit row address
 *   - linear probing whose step comes from the salt, and is odd
 *   - a capacity of a power of 2, grown by 2 before a batch that would
 *     take it past 1/1.5 full; an initial capacity of 4,096 entries
 *   - the hash of a key: a Murmur finalizer on each column, a fixed hash
 *     for a null, and the columns combined in order
 *   - the rows kept whole, hash included, in blocks that never move, so
 *     that a resize reads the rows in order and needs no new hash
 *   - a batch run as rounds: hash all rows, then probe all, then make the
 *     new groups, then compare the rows whose salt matched, then step on
 *     the rows that did not match
 *   - a new entry holds its salt at once, so that a later row of the
 *     same batch with the same key finds it and compares
 *
 * What is not kept (FX_DESIGN.md says what is next): radix partitions,
 * the adaptivity that skips lookups, the shortcuts for dictionary and
 * constant keys, clustered aggregates and combining tables of threads.
 * The spill is not DuckDB's either: at the limit the table is full, makes
 * no more groups, and gives the rows it has no group for to the caller, who
 * spills them (SPILL_PLAN.md, from hop's hash aggregation).
 * A null bit of a row is 1 for a null, so that a row with no null has
 * zero bytes there: NULLs are rare.
 */
#include <string.h>

#include <algorithm>
#include <new>

#include "fx_group.h"

namespace {

constexpr uint64_t SALT_MASK = 0xffff000000000000ull;
constexpr uint64_t PTR_MASK = 0x0000ffffffffffffull;
constexpr uint64_t NULL_HASH = 0xbf58476d1ce4e5b9ull;
constexpr uint64_t INITIAL_CAPACITY = 4096; /* DuckDB: 2 * 2048 */
/* The smallest table: one that takes a group under its load threshold. */
constexpr uint64_t LEAST_CAPACITY = 2;
constexpr double LOAD_FACTOR = 1.5;
constexpr uint64_t BLOCK_BYTES = 256 * 1024;

/* DuckDB's MurmurHash64: the finalizer of a 64-bit value. */
inline uint64_t mix64(uint64_t x) {
  x ^= x >> 32;
  x *= 0xd6e8feb86659fd93ull;
  x ^= x >> 32;
  x *= 0xd6e8feb86659fd93ull;
  x ^= x >> 32;
  return x;
}

/* The hash of the columns so far (a), then one more column's (b). */
inline uint64_t combine_hash(uint64_t a, uint64_t b) {
  a ^= a >> 32;
  a *= 0xd6e8feb86659fd93ull;
  return a ^ b;
}

/* The hash of a value: of 8 bytes as they are; of fewer, widened to 32
 * bits first, as DuckDB does. */
template <class T> inline uint64_t hash_value(T v) {
  if constexpr (sizeof(T) == 8)
    return mix64(static_cast<uint64_t>(v));
  else
    return mix64(static_cast<uint64_t>(static_cast<uint32_t>(v)));
}

/* The next place to look: a step of 1 to 31 from the salt's top 5 bits,
 * odd, so that every place of a power of 2 is reached. */
inline uint64_t next_slot(uint64_t off, uint64_t salt, uint64_t mask) {
  return (off + ((salt >> 59) | 1)) & mask;
}

/* The threshold of entries above which a table of capacity grows. */
inline uint64_t resize_threshold(uint64_t capacity) {
  return static_cast<uint64_t>(static_cast<double>(capacity) / LOAD_FACTOR);
}

/* Whether the w bytes at a and b are equal. */
inline bool same_bytes(const uint8_t *a, const uint8_t *b, uint32_t w) {
  switch (w) {
  case 1:
    return *a == *b;
  case 2:
  case 4:
  case 8:
    return 0 == memcmp(a, b, w);
  }
  return 0 == memcmp(a, b, w);
}

/* Hash column c of the keys for the rows sel[0..m): the first column
 * sets the hashes, the next ones combine into them. */
template <class T>
void hash_column(const fx_key_col_t &k, const uint32_t *sel, uint32_t m,
                 bool first, uint64_t *h) {
  const T *v = static_cast<const T *>(k.values);
  const uint8_t *f = k.flags;
  for (uint32_t i = 0; i < m; ++i) {
    const uint32_t r = sel[i];
    // NULLs are rare: with no flags the loop has no branch on them.
    const uint64_t x = f && (f[r] & TY_VEC_SKIP) ? NULL_HASH : hash_value(v[r]);
    h[i] = first ? x : combine_hash(h[i], x);
  }
}

} // namespace

void fx_group_table_t::init(const std::vector<fx_type_t> &key_types,
                            size_t aggs, uint64_t limit) {
  m_key_type = key_types;
  m_limit = limit;
  uint32_t off = static_cast<uint32_t>((key_types.size() + 7) / 8);
  for (fx_type_t t : key_types) {
    m_key_w.push_back(fx_type_width(t));
    m_key_off.push_back(off);
    off += fx_type_width(t);
  }
  m_hash_off = (off + 7) & ~7u;
  m_agg_off = m_hash_off + 8;
  m_row_w = m_agg_off + static_cast<uint32_t>(aggs * sizeof(cell_t));
  // A block is a sixty-fourth of the limit, at most 256 KB, so that a small
  // limit has room for its table and the last block, partly full, takes
  // little of the limit. A limit under a few rows makes blocks of one row.
  const uint64_t bytes = std::min<uint64_t>(BLOCK_BYTES, limit / 64);
  m_rows_per_block =
      static_cast<uint32_t>(std::max<uint64_t>(1, bytes / m_row_w));
  m_block_bytes = static_cast<uint64_t>(m_rows_per_block) * m_row_w;
  m_hash.resize(FX_BATCH_MAX);
  m_salt.resize(FX_BATCH_MAX);
  m_off.resize(FX_BATCH_MAX);
  m_empty.resize(FX_BATCH_MAX);
  m_compare.resize(FX_BATCH_MAX);
  m_no_match.resize(FX_BATCH_MAX);
}

/* Whether a table of capacity entries, and the rows, are in the limit: at
 * least one block of rows, so that a table is never made that can hold no
 * group. */
bool fx_group_table_t::entries_fit(uint64_t capacity) const {
  const uint64_t blocks = m_blocks.empty() ? 1 : m_blocks.size();
  return m_block_bytes * blocks + capacity * 8 <= m_limit;
}

/* Free the rows and the entries. */
void fx_group_table_t::release() {
  std::vector<std::unique_ptr<uint8_t[]>>().swap(m_blocks);
  std::vector<uint64_t>().swap(m_entries);
  m_count = 0;
  m_in_last = 0;
  m_mask = 0;
}

/* Make the table of capacity entries, and put the rows in it again. */
int fx_group_table_t::resize(uint64_t capacity) {
  // The old table is not read again: it is freed before the new one.
  std::vector<uint64_t>().swap(m_entries);
  m_entries.assign(capacity, 0);
  m_mask = capacity - 1;
  for (uint64_t g = 0; g < m_count; ++g) {
    const uint8_t *row = row_at(g);
    uint64_t hash;
    memcpy(&hash, row + m_hash_off, 8);
    const uint64_t salt = hash | PTR_MASK;
    uint64_t off = hash & m_mask;
    while (m_entries[off])
      off = next_slot(off, salt, m_mask);
    m_entries[off] = (salt & SALT_MASK) | reinterpret_cast<uintptr_t>(row);
  }
  return 0;
}

/* The place of the next row; nullptr at the limit, with the table full and
 * no error set, or nullptr with the error set. */
uint8_t *fx_group_table_t::new_row() {
  if (m_blocks.empty() || m_in_last == m_rows_per_block) {
    if (bytes() + m_block_bytes > m_limit) {
      m_full = true;
      return nullptr;
    }
    std::unique_ptr<uint8_t[]> b(new uint8_t[m_block_bytes]);
    // An entry keeps 48 bits of the address.
    if ((reinterpret_cast<uintptr_t>(b.get()) + m_block_bytes) & SALT_MASK) {
      fx_set_error(FX_ERR_UNSUPPORTED, "an address wider than 48 bits");
      return nullptr;
    }
    m_blocks.push_back(std::move(b));
    m_in_last = 0;
  }
  uint8_t *row =
      m_blocks.back().get() + static_cast<size_t>(m_in_last) * m_row_w;
  ++m_in_last;
  ++m_count;
  return row;
}

/* Write the group of batch row r into a new row: its keys and hash, and
 * zero cells. */
void fx_group_table_t::init_row(uint8_t *row, const fx_key_col_t *keys,
                                uint32_t r, uint64_t hash) const {
  memset(row, 0, m_row_w);
  for (size_t c = 0; c < m_key_type.size(); ++c) {
    const fx_key_col_t &k = keys[c];
    if (k.flags && (k.flags[r] & TY_VEC_SKIP))
      row[c >> 3] |= static_cast<uint8_t>(1u << (c & 7));
    else
      memcpy(row + m_key_off[c],
             static_cast<const uint8_t *>(k.values) +
                 static_cast<size_t>(r) * m_key_w[c],
             m_key_w[c]);
  }
  memcpy(row + m_hash_off, &hash, 8);
}

/* The hash of each of the rows sel[0..m), into m_hash[0..m). */
void fx_group_table_t::hash_batch(const fx_key_col_t *keys, const uint32_t *sel,
                                  uint32_t m) {
  fx_hash_keys(m_key_type, keys, sel, m, m_seed, m_hash.data());
}

void fx_hash_keys(const std::vector<fx_type_t> &types, const fx_key_col_t *keys,
                  const uint32_t *sel, uint32_t m, uint64_t seed,
                  uint64_t *out) {
  for (size_t c = 0; c < types.size(); ++c) {
    const bool first = 0 == c;
    switch (types[c]) {
    case TY_EVAL_I16:
      hash_column<int16_t>(keys[c], sel, m, first, out);
      break;
    case TY_EVAL_I32:
      hash_column<int32_t>(keys[c], sel, m, first, out);
      break;
    case TY_EVAL_I64:
      hash_column<int64_t>(keys[c], sel, m, first, out);
      break;
    case TY_EVAL_BOOL:
      hash_column<uint8_t>(keys[c], sel, m, first, out);
      break;
    default:
      break; /* floats are refused by the plan's check */
    }
  }
  // A level's seed goes through the whole hash: a row that shares bits of
  // the hash with others at one level does not at the next.
  if (seed) {
    for (uint32_t i = 0; i < m; ++i)
      out[i] = mix64(out[i] ^ seed);
  }
}

/*
 * Compare the n rows of list with the rows at their addresses, a key
 * column at a time: the rows that match stay in list, in order, and the
 * others go to no_match. Two nulls are equal. Returns the number of
 * others.
 */
uint32_t fx_group_table_t::match(const fx_key_col_t *keys, const uint32_t *sel,
                                 uint32_t *list, uint32_t n,
                                 uint8_t *const *addr,
                                 uint32_t *no_match) const {
  uint32_t nm = 0;
  for (size_t c = 0; c < m_key_type.size(); ++c) {
    const fx_key_col_t &k = keys[c];
    const uint32_t w = m_key_w[c];
    const uint8_t *values = static_cast<const uint8_t *>(k.values);
    uint32_t keep = 0;
    for (uint32_t j = 0; j < n; ++j) {
      const uint32_t idx = list[j];
      const uint32_t r = sel[idx];
      const uint8_t *row = addr[idx];
      const bool row_null = (row[c >> 3] >> (c & 7)) & 1;
      const bool in_null = k.flags && (k.flags[r] & TY_VEC_SKIP);
      const bool equal =
          row_null != in_null
              ? false
              : (row_null ||
                 same_bytes(row + m_key_off[c],
                            values + static_cast<size_t>(r) * w, w));
      if (equal)
        list[keep++] = idx;
      else
        no_match[nm++] = idx;
    }
    n = keep;
  }
  return nm;
}

int fx_group_table_t::find_or_create(const fx_key_col_t *keys,
                                     const uint32_t *sel, uint32_t m,
                                     uint8_t **addr, uint32_t *miss,
                                     uint32_t &nmiss) {
  nmiss = 0;
  if (0 == m)
    return 0;
  // 1. Make room for the whole batch, as if each row were a new group. If
  //    the limit has no room for that table, take the largest one that
  //    fits: a group is then made only while the table is under its load
  //    threshold. A table that cannot hold even the smallest is full.
  if (!m_full) {
    const uint64_t have = m_entries.size();
    uint64_t capacity = 0 == have ? INITIAL_CAPACITY : have;
    while (m_count + m > capacity || m_count + m > resize_threshold(capacity))
      capacity *= 2;
    if (capacity != have) {
      const uint64_t least = 0 == have ? LEAST_CAPACITY : have;
      while (capacity > least && !entries_fit(capacity))
        capacity /= 2;
      if (capacity == have) {
        // The table stays as it is, and may take groups until its threshold.
      } else if (!entries_fit(capacity))
        m_full = true;
      else if (0 != resize(capacity))
        return -1;
    }
  }
  // 2. Hash the rows, and find the first place and the salt of each. The
  //    first look at each place is made here, in a loop with no branch,
  //    so that the cache misses of the probe below are in flight together.
  hash_batch(keys, sel, m);
  // A table that never had an entry has none to probe: it is full, and
  // every row is a miss.
  if (m_entries.empty())
    return take_all(sel, m, miss, nmiss);
  // The groups the table takes before its load threshold: a batch that fits
  // the room never reaches it; one that does not fill the limit's table.
  const uint64_t room = resize_threshold(m_entries.size());
  uint64_t occupied = 0;
  for (uint32_t i = 0; i < m; ++i) {
    m_off[i] = m_hash[i] & m_mask;
    m_salt[i] = m_hash[i] | PTR_MASK;
    occupied += 0 != m_entries[m_off[i]];
  }

  // 3. Probe in rounds. A round looks at each row that has no group yet.
  const uint32_t *in = nullptr; /* nullptr: the rows 0..m in order */
  uint32_t remaining = m;
  for (uint64_t round = 0; remaining > 0; ++round) {
    if (round >= m_entries.size())
      return fx_set_error(FX_ERR_INTERNAL,
                          "the group table did not end a probe");
    uint32_t ne = 0, nc = 0;

    // 3a. Walk each row to an empty place or to one with its salt. At an
    //     empty place the row makes its group at once, so that a later row
    //     of this round with the same key finds it and compares. A full
    //     table makes none: the row is a miss.
    for (uint32_t j = 0; j < remaining; ++j) {
      const uint32_t idx = in ? in[j] : j;
      const uint64_t salt = m_salt[idx];
      uint64_t off = m_off[idx];
      for (uint64_t t = 0;; ++t) {
        if (t >= m_entries.size())
          return fx_set_error(FX_ERR_INTERNAL, "the group table is full");
        const uint64_t e = m_entries[off];
        if (0 == e) {
          ++ne;
          if (m_count >= room)
            m_full = true; /* the table is at its threshold, and cannot grow */
          uint8_t *row = m_full ? nullptr : new_row();
          if (nullptr == row) {
            if (!m_full)
              return -1;
            addr[idx] = nullptr;
            miss[nmiss++] = idx;
            break;
          }
          init_row(row, keys, sel[idx], m_hash[idx]);
          m_entries[off] =
              (salt & SALT_MASK) | reinterpret_cast<uintptr_t>(row);
          addr[idx] = row;
          break;
        }
        if ((e | PTR_MASK) == salt) {
          m_compare[nc++] = idx;
          break;
        }
        off = next_slot(off, salt, m_mask);
      }
      m_off[idx] = off;
    }
    // The loop of step 2 saw only the first places: it can see no more
    // places in use than this round found.
    if (0 == round && occupied > ne + nc)
      return fx_set_error(FX_ERR_INTERNAL, "the group table lost an entry");

    // 3b. Compare the rows whose salt matched with the row they found.
    uint32_t nm = 0;
    if (nc > 0) {
      for (uint32_t j = 0; j < nc; ++j) {
        const uint32_t idx = m_compare[j];
        addr[idx] =
            reinterpret_cast<uint8_t *>(m_entries[m_off[idx]] & PTR_MASK);
      }
      nm = match(keys, sel, m_compare.data(), nc, addr, m_no_match.data());
    }

    // 3c. A row that did not match steps on, and is looked at again.
    for (uint32_t j = 0; j < nm; ++j) {
      const uint32_t idx = m_no_match[j];
      m_off[idx] = next_slot(m_off[idx], m_salt[idx], m_mask);
    }
    in = m_no_match.data();
    remaining = nm;
  }
  // The rows of a miss came in the order of the rounds: put them in the
  // rows' order, so that a spill file keeps the input's.
  if (nmiss > 1)
    std::sort(miss, miss + nmiss);
  return 0;
}

/* A full table with no entry has no group: every row is a miss. */
int fx_group_table_t::take_all(const uint32_t *sel, uint32_t m, uint32_t *miss,
                               uint32_t &nmiss) {
  (void)sel;
  for (uint32_t i = 0; i < m; ++i)
    miss[nmiss++] = i;
  return 0;
}

void fx_group_table_t::read_key(const uint8_t *row, size_t c, uint8_t *out,
                                uint8_t &flag) const {
  const bool null = (row[c >> 3] >> (c & 7)) & 1;
  memcpy(out, row + m_key_off[c], m_key_w[c]);
  flag = null ? TY_VEC_NULL : 0;
}
