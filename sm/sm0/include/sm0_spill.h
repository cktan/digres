/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * sm0_spill.h -- a spill: records of an operator that does not fit its
 * memory, sent to a fixed number of row files by a hash, to be read
 * back and run again (../../RFILE.md). The design and the code are
 * those of hop's spill.c and mbloom.c (the author's), on sm0's row
 * files.
 *
 *   sm0::spill_options_t opt;
 *   sm0::spill_ptr_t sp;
 *   sm0::spill_open(reg.get(), opt, sp);
 *   void *dest;
 *   sm0::spill_emplace(sp, hval, len, dest);   // then memcpy len bytes
 *   sm0::spill_close(sp);                      // the writes are over
 *   for (int b = 0; b < sm0::spill_buckets(sp); b++) {
 *     sm0::rfilescan_t *scan = nullptr;
 *     sm0::rfilescan_open(reg, sm0::spill_rfile_id(sp, b), scan);
 *     ...
 *   }
 *                                              // sp goes: the files
 *                                              // go with it
 *
 * That is a registry in record mode. One in raw mode (sm0_rfile.h) takes
 * bytes in place of records, with spill_write, and its files are read by
 * rfilescan_peek. A record goes to bucket hval % buckets. To run a bucket again
 * with the same routing, give each level its own hash: spill_rehash mixes a
 * level's seed into the hash, as hop does, so that records that shared
 * a bucket part at the next level.
 *
 * A spill has one owner, on the thread of its registry. A call returns
 * 0, or -1 with the thread's error set. Nothing here throws.
 */
#ifndef SM0_SPILL_H
#define SM0_SPILL_H

#include "sm0_rfile.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace sm0 {

struct spill_t;

/* RAII for a spill: letting go of it frees it, which deletes its files. */
struct spill_freer_t {
  void operator()(spill_t *spill) const;
};
using spill_ptr_t = std::unique_ptr<spill_t, spill_freer_t>;

/* How a spill routes and filters. */
struct spill_options_t {
  /* The files: 1 to 1024. */
  int buckets = 8;
  /* Keep a bit for the hash of every record, so that spill_can_ignore
   * tells which hashes were never spilled, as a hash join needs. */
  bool bloom = false;
  /* The bits of the filter: 8 Mi bits, 1 MiB. Rounded up to a power of 2. */
  size_t bloom_bits = 8u << 20;
};

/*
 * Make a spill whose files are in the registry's directory. No file is
 * made until a record goes to it.
 *
 * Errors: SM_ERR_INVALID (buckets).
 */
int spill_open(rfile_registry_t *reg, const spill_options_t &options,
               spill_ptr_t &out);

/*
 * Close every file and delete it, and free the spill. The spill_ptr_t does
 * it as it goes. The spill holds the registry, which lives until it is gone.
 */
void spill_free(spill_t *spill);

/* The number of buckets. */
int spill_buckets(const spill_t *spill);

/*
 * Record mode: make room for a record of len bytes, with the hash hval,
 * in its bucket's file, and give its place in dest, to be copied at once.
 *
 * Errors: SM_ERR_INVALID (len, raw mode, or the writes are over), and
 * rfile's.
 */
int spill_emplace(spill_t *spill, uint64_t hval, uint32_t len, void *&dest);

/* Record mode: add a copy of record: emplace, and copy. */
int spill_put(spill_t *spill, uint64_t hval, std::string_view record);

/*
 * Raw mode: add the n bytes of data to the file of the bucket of hval. The
 * caller frames its records, and the hash is stored nowhere. Each call counts
 * as a row in spill_rows.
 *
 * Errors: SM_ERR_INVALID (record mode, or the writes are over), and
 * rfile's.
 */
int spill_write(spill_t *spill, uint64_t hval, const void *data, size_t n);

/*
 * End the writes: flush and close every file, which stays to be read
 * by its id. It may be called again. At the first failure the call stops
 * writing: the files after it are discarded, with their buffers, and
 * deleted, so that a host that refuses a growth is asked once. The spill
 * is then good for spill_free alone.
 */
int spill_close(spill_t *spill);

/* The id of the file of a bucket, for rfilescan_open. */
int spill_rfile_id(const spill_t *spill, int bucket);

/* The records in a bucket, and in all: in raw mode, the spill_write calls. */
uint64_t spill_rows(const spill_t *spill, int bucket);
uint64_t spill_rows(const spill_t *spill);

/* The bytes of the records, without their headers, in all buckets. */
uint64_t spill_bytes(const spill_t *spill);

/*
 * True if no record with this hash was spilled, so a record that could
 * match only a spilled one may be dropped. False if one may have been:
 * the filter has a bit for each hash and no more. With no filter in the
 * options it is always false.
 */
bool spill_can_ignore(const spill_t *spill, uint64_t hval);

/* Mix a level's seed into a hash, so that a level routes its own way. */
inline uint64_t spill_rehash(uint64_t hval, uint64_t seed) {
  uint64_t x = hval ^ (seed * 0x9e3779b97f4a7c15ull);
  x ^= x >> 32;
  x *= 0xd6e8feb86659fd93ull;
  x ^= x >> 32;
  x *= 0xd6e8feb86659fd93ull;
  x ^= x >> 32;
  return x;
}

} // namespace sm0

#endif /* SM0_SPILL_H */
