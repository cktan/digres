/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_spill.h -- the rows of a grouped aggregation that do not fit the
 * table: written to 16 files by their hash, and read back as a source
 * (SPILL_PLAN.md). The files are sm0's row files in raw mode
 * (sm/RFILE.md), and
 * the files of a level are an sm0 spill.
 *
 * The bucket routing and the write buffer of a file are the design of
 * hop's spill.c and rfile.c (github.com/cktan/hop), which its author
 * owns, now in sm0, and used here for fixed-width rows with no header.
 */
#ifndef FX_SPILL_H
#define FX_SPILL_H

#include <memory>
#include <vector>

#include "fx_internal.h"
#include "sm0_rfile.h"
#include "sm0_spill.h"

/* The files of a level. */
constexpr uint32_t FX_SPILL_FILES = 16;

/* The bytes a file's buffer holds before it is written. */
constexpr uint32_t FX_SPILL_BUFFER = 64 * 1024;

/* The most rows the writer packs at once. */
constexpr uint32_t FX_SPILL_PACK = 256;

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

  /*
   * Write row r of the columns into dest, width bytes: values[c] and
   * flags[c] (or nullptr) are column c's.
   */
  void pack(const void *const *values, const uint8_t *const *flags, uint32_t r,
            uint8_t *dest) const;

  /*
   * Write the n rows of rows into dest, one after another, each as pack
   * writes it. It copies a column at a time, which is faster.
   */
  void pack_rows(const void *const *values, const uint8_t *const *flags,
                 const uint32_t *rows, uint32_t n, uint8_t *dest) const;
};

/*
 * The registry of the row files of one execution and its children, which
 * share it: the last one to let go frees it, and with it every file left.
 * The sm0 registry is itself shared; this adds the plan's spill, for the
 * host's check, and what every level wrote, for fx_stats_t.
 */
struct fx_spill_registry_t {
  sm0::rfile_registry_ptr_t reg;
  fx_spill_t cfg;
  uint64_t rows = 0;  /* of the writers that have finished */
  uint64_t bytes = 0; /* of those rows */
  uint32_t depth = 0; /* the levels that have spilled */
};

/* Put what the files of reg took into out; reg may be empty. */
void fx_spill_stats(const fx_spill_registry_t *reg, fx_stats_t &out);

/*
 * Make a registry for the plan's spill, with buffers of buffer_bytes. Returns
 * 0, or -1 with the error set.
 */
int fx_spill_registry_open(const fx_spill_t &cfg,
                           std::shared_ptr<fx_spill_registry_t> &out,
                           uint32_t buffer_bytes = FX_SPILL_BUFFER);

/* Call the host's check, if it has one. Returns 0, or -1 with the error set. */
int fx_spill_check(const fx_spill_registry_t &reg);

/*
 * The writer of a level: an sm0 spill of 16 files, one for each bucket, made
 * at the first row that goes to it.
 */
class fx_spill_writer_t {
public:
  /* Use the registry and the layout, for the spill of an execution level
   * spills deep. Returns 0, or -1 with the error set. */
  int init(const std::shared_ptr<fx_spill_registry_t> &reg,
           const fx_spill_layout_t &layout, int level = 0);

  /*
   * Add row r of the columns to the file of bucket: values[c] and flags[c]
   * (or nullptr) are column c's. Returns 0, or -1 with the error set.
   */
  int put(uint32_t bucket, const void *const *values,
          const uint8_t *const *flags, uint32_t r);

  /*
   * Add the n rows of rows, at most FX_SPILL_PACK, in their order, as put
   * adds one: row rows[i] to the file of buckets[i]. Returns 0, or -1 with
   * the error set.
   */
  int put_rows(const uint32_t *buckets, const void *const *values,
               const uint8_t *const *flags, const uint32_t *rows, uint32_t n);

  /*
   * Add a row that is already in the layout's bytes, the layout's width of
   * them at row, to the file of bucket. Returns 0, or -1 with the error set.
   */
  int put_row(uint32_t bucket, const uint8_t *row);

  /* End the writes, flush every file, and count them in the registry.
   * Returns 0, or -1. */
  int finish();

  /* The rows put, in all the files. */
  uint64_t rows() const;

  /* Whether the bucket has a file, with rows. */
  bool has(uint32_t bucket) const;

  /* The rows put to the bucket. */
  uint64_t rows_in(uint32_t bucket) const;

  /* The id of the file of a bucket, for fx_spill_open_source: -1 if none. */
  int take(uint32_t bucket) const;

private:
  std::shared_ptr<fx_spill_registry_t> m_reg;
  fx_spill_layout_t m_layout;
  sm0::spill_ptr_t m_spill;    /* its files go with it */
  std::vector<uint8_t> m_rows; /* the rows being made: FX_SPILL_PACK */
};

/*
 * A source of the rows of a spill file, up to its end. The source owns the
 * file: its close deletes it. Returns 0, or -1 with the error set, in which
 * case the file is deleted too.
 */
int fx_spill_open_source(const std::shared_ptr<fx_spill_registry_t> &reg,
                         const fx_spill_layout_t &layout, int file,
                         fx_source_t &out);

#endif /* FX_SPILL_H */
