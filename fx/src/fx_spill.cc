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
#include "sm0.h"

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

void fx_spill_layout_t::pack(const void *const *values,
                             const uint8_t *const *flags, uint32_t r,
                             uint8_t *dest) const {
  memset(dest, 0, width);
  for (size_t c = 0; c < type.size(); ++c) {
    if (flags[c] && (flags[c][r] & TY_VEC_SKIP)) {
      dest[c >> 3] |= static_cast<uint8_t>(1u << (c & 7));
      continue;
    }
    const uint32_t w = fx_type_width(type[c]);
    memcpy(dest + off[c],
           static_cast<const uint8_t *>(values[c]) + static_cast<size_t>(r) * w,
           w);
  }
}

/* Fail with sm0's message: the error of an sm0 call that returned -1. */
static int sm0_failed() { return fx_set_error(FX_ERR_SPILL, sm0::errmsg()); }

int fx_spill_check(const fx_spill_registry_t &reg) {
  const fx_spill_t &sp = reg.cfg;
  if (nullptr != sp.check && 0 != sp.check(sp.ctx))
    return fx_set_error(FX_ERR_SPILL, "the host stopped the spill");
  return 0;
}

int fx_spill_registry_open(const fx_spill_t &cfg,
                           std::shared_ptr<fx_spill_registry_t> &out,
                           uint32_t buffer_bytes) {
  auto r = std::make_shared<fx_spill_registry_t>();
  r->cfg = cfg;
  sm0::rfile_options_t opt;
  opt.dir = cfg.dir;
  if (nullptr != cfg.prefix)
    opt.prefix = cfg.prefix;
  else
    opt.prefix = "fx_spill";
  opt.buffer_bytes = buffer_bytes;
  // The rows are fixed-width: fx frames them, and a file has no header.
  opt.raw = true;
  opt.grow = cfg.grow;
  opt.gone = cfg.gone;
  opt.hook_ctx = cfg.ctx;
  if (0 != sm0::rfile_registry_open(opt, r->reg))
    return sm0_failed();
  out = std::move(r);
  return 0;
}

int fx_spill_writer_t::init(const std::shared_ptr<fx_spill_registry_t> &reg,
                            const fx_spill_layout_t &layout) {
  m_reg = reg;
  m_layout = layout;
  m_row.resize(layout.width);
  sm0::spill_options_t opt;
  opt.buckets = FX_SPILL_FILES;
  if (0 != sm0::spill_open(reg->reg.get(), opt, m_spill))
    return sm0_failed();
  return 0;
}

int fx_spill_writer_t::put(uint32_t bucket, const void *const *values,
                           const uint8_t *const *flags, uint32_t r) {
  uint8_t *row = m_row.data();
  m_layout.pack(values, flags, r, row);
  // The bucket is the hash: the spill routes by hash % 16.
  if (0 != sm0::spill_write(m_spill.get(), bucket, row, m_layout.width))
    return sm0_failed();
  return 0;
}

int fx_spill_writer_t::put_row(uint32_t bucket, const uint8_t *row) {
  if (0 != sm0::spill_write(m_spill.get(), bucket, row, m_layout.width))
    return sm0_failed();
  return 0;
}

int fx_spill_writer_t::finish() {
  if (0 != sm0::spill_close(m_spill.get()))
    return sm0_failed();
  return 0;
}

uint64_t fx_spill_writer_t::rows() const {
  return !m_spill ? 0 : sm0::spill_rows(m_spill.get());
}

uint64_t fx_spill_writer_t::rows_in(uint32_t bucket) const {
  return !m_spill ? 0
                  : sm0::spill_rows(m_spill.get(), static_cast<int>(bucket));
}

bool fx_spill_writer_t::has(uint32_t bucket) const {
  return m_spill &&
         sm0::spill_rows(m_spill.get(), static_cast<int>(bucket)) > 0;
}

int fx_spill_writer_t::take(uint32_t bucket) const {
  return has(bucket)
             ? sm0::spill_rfile_id(m_spill.get(), static_cast<int>(bucket))
             : -1;
}

namespace {

/* A spill file being read as a source: a scan of its rows, and the columns of
 * the batch given. */
struct reader_t {
  std::shared_ptr<fx_spill_registry_t> reg; /* outlives the scan */
  fx_spill_layout_t layout;
  sm0::rfilescan_t *scan = nullptr;
  std::vector<std::vector<uint8_t>> values;
  std::vector<std::vector<uint8_t>> flags;

  /* Close the scan, and delete the file. */
  ~reader_t() { sm0::rfilescan_close(scan, true); }
};

/* The source's next: up to max_n rows of the file, as flat columns. */
int reader_next(void *ctx, uint32_t max_n, fx_batch_t &batch) {
  reader_t &rd = *static_cast<reader_t *>(ctx);
  const size_t nc = rd.layout.type.size();
  uint32_t n = 0;
  bool any_null = false;
  if (max_n > FX_BATCH_MAX)
    max_n = FX_BATCH_MAX;
  if (0 != fx_spill_check(*rd.reg))
    return -1;
  while (n < max_n) {
    const void *data;
    size_t avail;
    if (0 != sm0::rfilescan_peek(rd.scan, rd.layout.width, data, avail))
      return sm0_failed();
    if (0 == avail)
      break;
    if (avail < rd.layout.width)
      return fx_set_error(FX_ERR_SPILL, "a spill file ends within a row");
    const uint8_t *row = static_cast<const uint8_t *>(data);
    for (size_t c = 0; c < nc; ++c) {
      const uint32_t w = fx_type_width(rd.layout.type[c]);
      const bool null = (row[c >> 3] >> (c & 7)) & 1;
      rd.flags[c][n] = null ? TY_VEC_NULL : 0;
      any_null |= null;
      memcpy(rd.values[c].data() + static_cast<size_t>(n) * w,
             row + rd.layout.off[c], w);
    }
    sm0::rfilescan_consume(rd.scan, rd.layout.width);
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

/* The source's close: delete the file, and free the reader. */
void reader_close(void *ctx) { delete static_cast<reader_t *>(ctx); }

} // namespace

int fx_spill_open_source(const std::shared_ptr<fx_spill_registry_t> &reg,
                         const fx_spill_layout_t &layout, int file,
                         fx_source_t &out) {
  std::unique_ptr<reader_t> rd;
  try {
    rd = std::make_unique<reader_t>();
    rd->reg = reg;
    rd->layout = layout;
    for (fx_type_t t : layout.type) {
      rd->values.emplace_back(static_cast<size_t>(fx_type_width(t)) *
                              FX_BATCH_MAX);
      rd->flags.emplace_back(FX_BATCH_MAX);
    }
    if (0 != sm0::rfilescan_open(reg->reg.get(), file, rd->scan)) {
      sm0::rfile_drop(reg->reg.get(), file);
      return sm0_failed();
    }
  } catch (const std::bad_alloc &) {
    // The file is the source's from this call, and goes with it.
    sm0::rfile_drop(reg->reg.get(), file);
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  }
  out = {reader_next, reader_close, rd.release()};
  return 0;
}
