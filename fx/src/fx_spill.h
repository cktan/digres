/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_spill.h -- the rows of a grouped aggregation that do not fit the
 * table: written to 16 files by their hash, and read back as a source
 * (SPILL_PLAN.md). The files are the caller's (fx_spill_t in fx.h).
 *
 * The bucket routing and the write buffer of a file are the design of
 * hop's spill.c and rfile.c (github.com/cktan/hop), which its author
 * owns, changed to call back for a file and to write fixed-width rows.
 */
#ifndef FX_SPILL_H
#define FX_SPILL_H

#include <memory>
#include <vector>

#include "fx_internal.h"

/* The files of a level. */
constexpr uint32_t FX_SPILL_FILES = 16;

/* The bytes a file's buffer holds before it is written. */
constexpr uint32_t FX_SPILL_BUFFER = 64 * 1024;

/* The deepest level that may spill: the next would need an 11th. */
constexpr int FX_SPILL_MAX_LEVEL = 10;

/* The file of a row: bits 32 to 35 of its hash. The table's own index is
 * the low bits, and its salt the upper 16, so these are free. */
inline uint32_t fx_spill_bucket(uint64_t hash) {
  return static_cast<uint32_t>(hash >> 32) & (FX_SPILL_FILES - 1);
}

/* The seed of a level: 0 for the first, then an odd multiple of a
 * constant, so that the levels' hashes differ. */
inline uint64_t fx_spill_seed(int level) {
  return 0 == level ? 0 : static_cast<uint64_t>(level) * 0x9e3779b97f4a7c15ull;
}

/*
 * The bytes of one row: [null bits][each column], the bits 1 for null, a
 * bit a column rounded up to bytes, and a null column's bytes zero.
 */
struct fx_spill_layout_t {
  std::vector<fx_type_t> type;
  std::vector<uint32_t> off; /* of each column's value */
  uint32_t width = 0;        /* of the row */

  /* Make the layout of the columns of types. */
  void init(const std::vector<fx_type_t> &types);
};

/*
 * The writer of a level: a file for each of the 16 buckets, made at the
 * first row that goes to it, and a buffer for each.
 */
class fx_spill_writer_t {
public:
  fx_spill_writer_t() {
    for (int &f : m_file)
      f = -1;
  }

  /* Drop the files the writer still has. */
  ~fx_spill_writer_t();

  /* Use the callbacks and the layout, with buffers of buffer_bytes. */
  void init(const fx_spill_t &cb, const fx_spill_layout_t &layout,
            uint32_t buffer_bytes = FX_SPILL_BUFFER);

  /*
   * Add row r of the columns to the file of bucket: values[c] and flags[c]
   * (or nullptr) are column c's. Returns 0, or -1 with the error set.
   */
  int put(uint32_t bucket, const void *const *values,
          const uint8_t *const *flags, uint32_t r);

  /* Write the buffers, and rewind every file. Returns 0, or -1. */
  int finish();

  /* The rows put, in all the files. */
  uint64_t rows() const { return m_rows; }

  /* Whether the bucket has a file. */
  bool has(uint32_t bucket) const { return m_made[bucket]; }

  /* The file of a bucket, given up so that the writer does not drop it:
   * -1 if the bucket has none. */
  int take(uint32_t bucket);

private:
  int flush(uint32_t bucket);

  fx_spill_t m_cb;
  fx_spill_layout_t m_layout;
  uint32_t m_buffer_bytes = 0;
  int m_file[FX_SPILL_FILES];
  bool m_made[FX_SPILL_FILES] = {};
  std::vector<uint8_t> m_buf[FX_SPILL_FILES];
  uint32_t m_used[FX_SPILL_FILES] = {};
  uint64_t m_rows = 0;
};

/*
 * A source of the rows of a spill file, up to its end. The source owns the
 * file: its close drops it, once. Returns 0, or -1 with the error set, in
 * which case the file is dropped too.
 */
int fx_spill_open_source(const fx_spill_t &cb, const fx_spill_layout_t &layout,
                         int file, fx_source_t &out);

#endif /* FX_SPILL_H */
