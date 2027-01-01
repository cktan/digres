/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_spill.cc -- the writer of a level's spill files, and the source that
 * reads one back. fx_spill.h says what is taken from hop.
 */
#include <string.h>

#include <algorithm>
#include <new>
#include <type_traits>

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

/*
 * Call f with the width w of a type as a constant, so that the memcpy() of a
 * value in f is a load and a store, and not a call.
 */
template <class F> static inline void with_width(uint32_t w, F f) {
  switch (w) {
  case 1:
    return f(std::integral_constant<uint32_t, 1>());
  case 2:
    return f(std::integral_constant<uint32_t, 2>());
  case 4:
    return f(std::integral_constant<uint32_t, 4>());
  case 8:
    return f(std::integral_constant<uint32_t, 8>());
  default:
    return f(std::integral_constant<uint32_t, 16>());
  }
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
    const uint8_t *src = static_cast<const uint8_t *>(values[c]);
    with_width(fx_type_width(type[c]), [&](auto w) {
      memcpy(dest + off[c], src + static_cast<size_t>(r) * w(), w());
    });
  }
}

void fx_spill_layout_t::pack_rows(const void *const *values,
                                  const uint8_t *const *flags,
                                  const uint32_t *rows, uint32_t n,
                                  uint8_t *dest) const {
  const size_t step = width;
  memset(dest, 0, n * step);
  for (size_t c = 0; c < type.size(); ++c) {
    const uint8_t *src = static_cast<const uint8_t *>(values[c]);
    const uint8_t *f = flags[c];
    uint8_t *to = dest + off[c];
    uint8_t *bits = dest + (c >> 3);
    const uint8_t bit = static_cast<uint8_t>(1u << (c & 7));
    with_width(fx_type_width(type[c]), [&](auto w) {
      if (nullptr == f) {
        for (uint32_t i = 0; i < n; ++i)
          memcpy(to + i * step, src + static_cast<size_t>(rows[i]) * w(), w());
        return;
      }
      for (uint32_t i = 0; i < n; ++i) {
        if (f[rows[i]] & TY_VEC_SKIP)
          bits[i * step] |= bit;
        else
          memcpy(to + i * step, src + static_cast<size_t>(rows[i]) * w(), w());
      }
    });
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

void fx_spill_stats(const fx_spill_registry_t *reg, fx_stats_t &out) {
  if (nullptr == reg)
    return;
  out.spill_rows = reg->rows;
  out.spill_bytes = reg->bytes;
  out.spill_depth = reg->depth;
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
  // Raw mode: the rows are fixed-width, and fx frames them.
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
                            const fx_spill_layout_t &layout, int level) {
  m_reg = reg;
  m_layout = layout;
  m_rows.resize(static_cast<size_t>(FX_SPILL_PACK) * layout.width);
  sm0::spill_options_t opt;
  opt.buckets = FX_SPILL_FILES;
  if (0 != sm0::spill_open(reg->reg.get(), opt, m_spill))
    return sm0_failed();
  reg->depth = std::max(reg->depth, static_cast<uint32_t>(level) + 1);
  return 0;
}

int fx_spill_writer_t::put(uint32_t bucket, const void *const *values,
                           const uint8_t *const *flags, uint32_t r) {
  uint8_t *row = m_rows.data();
  m_layout.pack(values, flags, r, row);
  // The bucket is the hash: the spill routes by hash % 16.
  if (0 != sm0::spill_write(m_spill.get(), bucket, row, m_layout.width))
    return sm0_failed();
  return 0;
}

int fx_spill_writer_t::put_rows(const uint32_t *buckets,
                                const void *const *values,
                                const uint8_t *const *flags,
                                const uint32_t *rows, uint32_t n) {
  const size_t width = m_layout.width;
  m_layout.pack_rows(values, flags, rows, n, m_rows.data());
  for (uint32_t i = 0; i < n; ++i) {
    if (0 != sm0::spill_write(m_spill.get(), buckets[i],
                              m_rows.data() + i * width, width))
      return sm0_failed();
  }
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
  m_reg->rows += sm0::spill_rows(m_spill.get());
  m_reg->bytes += sm0::spill_bytes(m_spill.get());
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

/* Copy column c of the n rows at rows, in layout's bytes, to values and to
 * flags. Returns whether one of them is null. */
bool unpack_column(const fx_spill_layout_t &layout, size_t c,
                   const uint8_t *rows, uint32_t n, uint8_t *values,
                   uint8_t *flags) {
  const size_t step = layout.width;
  const uint8_t *from = rows + layout.off[c];
  with_width(fx_type_width(layout.type[c]), [&](auto w) {
    for (uint32_t i = 0; i < n; ++i)
      memcpy(values + static_cast<size_t>(i) * w(), from + i * step, w());
  });
  const uint8_t *bits = rows + (c >> 3);
  uint8_t any = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const uint8_t null = (bits[i * step] >> (c & 7)) & 1;
    flags[i] = null ? TY_VEC_NULL : 0;
    any |= null;
  }
  return 0 != any;
}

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
    // The whole rows in the scan's buffer, as many as the batch has room
    // for, a column at a time.
    const size_t width = rd.layout.width;
    const uint32_t k =
        static_cast<uint32_t>(std::min<size_t>(avail / width, max_n - n));
    const uint8_t *rows = static_cast<const uint8_t *>(data);
    for (size_t c = 0; c < nc; ++c) {
      const size_t at =
          static_cast<size_t>(n) * fx_type_width(rd.layout.type[c]);
      any_null |= unpack_column(rd.layout, c, rows, k, rd.values[c].data() + at,
                                rd.flags[c].data() + n);
    }
    sm0::rfilescan_consume(rd.scan, k * width);
    n += k;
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
