/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * mem_source.h -- a source of batches kept in memory, for the tests.
 */
#ifndef FX_TEST_MEM_SOURCE_H
#define FX_TEST_MEM_SOURCE_H

#include <string.h>

#include <vector>

#include "fx.h"

/* A column of one batch: flat values, or codes into a dictionary. */
struct mem_col_t {
  std::vector<uint8_t> values;
  std::vector<uint8_t> flags; /* empty: no null */
  std::vector<uint16_t> codes;
  uint32_t dict_n = 0;
  uint32_t n = 0;
  uint32_t skew = 0; /* the values start this many bytes into the vector */
};

struct mem_batch_t {
  uint32_t n = 0;
  std::vector<mem_col_t> cols;
  std::vector<uint8_t> dead; /* empty: every row is live */
};

/* A column of n values of T, with the rows in nulls null. */
template <class T>
mem_col_t col_of(const std::vector<T> &v,
                 const std::vector<uint32_t> &nulls = {}) {
  mem_col_t c;
  c.n = static_cast<uint32_t>(v.size());
  c.values.resize(v.size() * sizeof(T));
  if (!v.empty())
    memcpy(c.values.data(), v.data(), c.values.size());
  if (!nulls.empty()) {
    c.flags.assign(v.size(), 0);
    for (uint32_t r : nulls)
      c.flags[r] = TY_VEC_NULL;
  }
  return c;
}

/* A dictionary column: row i is dict[codes[i]]. */
template <class T>
mem_col_t dict_of(const std::vector<T> &dict,
                  const std::vector<uint16_t> &codes) {
  mem_col_t c = col_of(dict);
  c.n = static_cast<uint32_t>(codes.size());
  c.dict_n = static_cast<uint32_t>(dict.size());
  c.codes = codes;
  return c;
}

/* The batches a source gives, and what happened to it. */
struct mem_source_t {
  std::vector<mem_batch_t> batches;
  size_t pos = 0;
  int fail_at = -1; /* the batch whose read fails */
  int closed = 0;
};

/* The source's next: one batch of the list a time. */
inline int mem_next(void *ctx, uint32_t, fx_batch_t &out) {
  auto *s = static_cast<mem_source_t *>(ctx);
  if (static_cast<int>(s->pos) == s->fail_at)
    return fx_set_error(FX_ERR_SOURCE, "the disk is gone");
  if (s->pos == s->batches.size())
    return 1;
  const mem_batch_t &b = s->batches[s->pos++];
  out.n = b.n;
  for (size_t c = 0; c < b.cols.size(); ++c) {
    const mem_col_t &m = b.cols[c];
    out.cols[c].n = m.n;
    out.cols[c].values = m.values.data() + m.skew;
    out.cols[c].codes = m.codes.empty() ? nullptr : m.codes.data();
    out.cols[c].dict_n = m.dict_n;
    out.cols[c].flags = m.flags.empty() ? nullptr : m.flags.data();
  }
  out.dead = b.dead.empty() ? nullptr : b.dead.data();
  return 0;
}

/* The source's close: count it. */
inline void mem_close(void *ctx) { ++static_cast<mem_source_t *>(ctx)->closed; }

/* The fx_source_t of a memory source. */
inline fx_source_t mem_src(mem_source_t &s) {
  return {mem_next, mem_close, &s};
}

/* The i-th value of a result column, as a T. */
template <class T> T result_at(const fx_out_col_t &c, uint32_t i) {
  T v;
  memcpy(&v, static_cast<const uint8_t *>(c.values) + i * sizeof(T), sizeof(T));
  return v;
}

#endif /* FX_TEST_MEM_SOURCE_H */
