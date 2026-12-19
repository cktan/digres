/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_spill.cc -- the writer of a level's spill files, and the source that
 * reads one back. fx_spill.h says what is taken from hop.
 */
#include <string.h>

#include <new>

#include "fx_spill.h"

void fx_spill_layout_t::init(const std::vector<fx_type_t> &types) {
  type = types;
  off.clear();
  uint32_t o = static_cast<uint32_t>((types.size() + 7) / 8);
  for (fx_type_t t : types) {
    off.push_back(o);
    o += fx_type_width(t);
  }
  width = o;
}

void fx_spill_writer_t::init(const fx_spill_t &cb,
                             const fx_spill_layout_t &layout,
                             uint32_t buffer_bytes) {
  m_cb = cb;
  m_layout = layout;
  // A buffer holds whole rows, and at least one.
  m_buffer_bytes = buffer_bytes / layout.width * layout.width;
  if (0 == m_buffer_bytes)
    m_buffer_bytes = layout.width;
}

fx_spill_writer_t::~fx_spill_writer_t() {
  for (uint32_t b = 0; b < FX_SPILL_FILES; ++b) {
    if (m_made[b])
      m_cb.drop(m_cb.ctx, m_file[b]);
  }
}

/* Write the buffer of a bucket, and empty it. */
int fx_spill_writer_t::flush(uint32_t bucket) {
  if (0 == m_used[bucket])
    return 0;
  const uint32_t n = m_used[bucket];
  m_used[bucket] = 0;
  return m_cb.write(m_cb.ctx, m_file[bucket], m_buf[bucket].data(), n);
}

int fx_spill_writer_t::put(uint32_t bucket, const void *const *values,
                           const uint8_t *const *flags, uint32_t r) {
  if (!m_made[bucket]) {
    // The file is made at its first row: a plan that fits makes none.
    if (0 != m_cb.create(m_cb.ctx, &m_file[bucket]))
      return -1;
    m_made[bucket] = true;
    m_buf[bucket].resize(m_buffer_bytes);
  }
  if (m_used[bucket] + m_layout.width > m_buffer_bytes && 0 != flush(bucket))
    return -1;
  uint8_t *row = m_buf[bucket].data() + m_used[bucket];
  memset(row, 0, m_layout.width);
  for (size_t c = 0; c < m_layout.type.size(); ++c) {
    if (flags[c] && (flags[c][r] & TY_VEC_SKIP)) {
      row[c >> 3] |= static_cast<uint8_t>(1u << (c & 7));
      continue;
    }
    const uint32_t w = fx_type_width(m_layout.type[c]);
    memcpy(row + m_layout.off[c],
           static_cast<const uint8_t *>(values[c]) + static_cast<size_t>(r) * w,
           w);
  }
  m_used[bucket] += m_layout.width;
  ++m_rows;
  return 0;
}

int fx_spill_writer_t::finish() {
  for (uint32_t b = 0; b < FX_SPILL_FILES; ++b) {
    if (!m_made[b])
      continue;
    if (0 != flush(b) || 0 != m_cb.rewind(m_cb.ctx, m_file[b]))
      return -1;
    std::vector<uint8_t>().swap(m_buf[b]);
  }
  return 0;
}

int fx_spill_writer_t::take(uint32_t bucket) {
  if (!m_made[bucket])
    return -1;
  m_made[bucket] = false;
  return m_file[bucket];
}

namespace {

/* A spill file being read as a source: a buffer of its rows' bytes, and the
 * columns of the batch given. */
struct reader_t {
  fx_spill_t cb;
  fx_spill_layout_t layout;
  int file = -1;
  bool at_end = false;
  std::vector<uint8_t> buf;
  size_t pos = 0, end = 0;
  std::vector<std::vector<uint8_t>> values;
  std::vector<std::vector<uint8_t>> flags;
};

/* Have at least one row in the buffer; 1 at the end of the file, -1 with
 * the error set. */
int fill(reader_t &rd) {
  if (rd.end - rd.pos >= rd.layout.width)
    return 0;
  if (rd.at_end) {
    if (rd.end != rd.pos)
      return fx_set_error(FX_ERR_SPILL, "a spill file ends within a row");
    return 1;
  }
  // Move the bytes left to the front, and read after them.
  memmove(rd.buf.data(), rd.buf.data() + rd.pos, rd.end - rd.pos);
  rd.end -= rd.pos;
  rd.pos = 0;
  while (rd.end - rd.pos < rd.layout.width) {
    uint32_t got = 0;
    if (0 != rd.cb.read(rd.cb.ctx, rd.file, rd.buf.data() + rd.end,
                        static_cast<uint32_t>(rd.buf.size() - rd.end), &got))
      return -1;
    if (0 == got) {
      rd.at_end = true;
      if (rd.end != rd.pos)
        return fx_set_error(FX_ERR_SPILL, "a spill file ends within a row");
      return 1;
    }
    rd.end += got;
  }
  return 0;
}

/* The source's next: up to max_n rows of the file, as flat columns. */
int reader_next(void *ctx, uint32_t max_n, fx_batch_t &batch) {
  reader_t &rd = *static_cast<reader_t *>(ctx);
  const size_t nc = rd.layout.type.size();
  uint32_t n = 0;
  bool any_null = false;
  if (max_n > FX_BATCH_MAX)
    max_n = FX_BATCH_MAX;
  while (n < max_n) {
    const int rc = fill(rd);
    if (rc < 0)
      return -1;
    if (rc > 0)
      break;
    const uint8_t *row = rd.buf.data() + rd.pos;
    for (size_t c = 0; c < nc; ++c) {
      const uint32_t w = fx_type_width(rd.layout.type[c]);
      const bool null = (row[c >> 3] >> (c & 7)) & 1;
      rd.flags[c][n] = null ? TY_VEC_NULL : 0;
      any_null |= null;
      memcpy(rd.values[c].data() + static_cast<size_t>(n) * w,
             row + rd.layout.off[c], w);
    }
    rd.pos += rd.layout.width;
    ++n;
  }
  if (0 == n)
    return 1;
  batch.n = n;
  for (size_t c = 0; c < nc; ++c) {
    batch.cols[c].n = n;
    batch.cols[c].values = rd.values[c].data();
    batch.cols[c].codes = nullptr;
    batch.cols[c].dict_n = 0;
    batch.cols[c].flags = any_null ? rd.flags[c].data() : nullptr;
  }
  return 0;
}

/* The source's close: drop the file, and free the reader. */
void reader_close(void *ctx) {
  reader_t *rd = static_cast<reader_t *>(ctx);
  rd->cb.drop(rd->cb.ctx, rd->file);
  delete rd;
}

} // namespace

int fx_spill_open_source(const fx_spill_t &cb, const fx_spill_layout_t &layout,
                         int file, fx_source_t &out) {
  reader_t *rd = nullptr;
  try {
    rd = new reader_t;
    rd->cb = cb;
    rd->layout = layout;
    rd->file = file;
    rd->buf.resize(static_cast<size_t>(FX_SPILL_BUFFER) + layout.width);
    for (fx_type_t t : layout.type) {
      rd->values.emplace_back(static_cast<size_t>(fx_type_width(t)) *
                              FX_BATCH_MAX);
      rd->flags.emplace_back(FX_BATCH_MAX);
    }
  } catch (const std::bad_alloc &) {
    // The file is the source's from this call, even if it was not made.
    cb.drop(cb.ctx, file);
    delete rd;
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  }
  out = {reader_next, reader_close, rd};
  return 0;
}
