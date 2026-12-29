/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * spill.cc -- a spill (include/sm0_spill.h, ../../RFILE.md). The design
 * and the code are those of hop's spill.c and mbloom.c (the author's),
 * on sm0's row files.
 */
#include "sm0_spill.h"

#include "sm0_error.h"

#include <string.h>

#include <algorithm>
#include <bit>
#include <vector>

namespace sm0 {

namespace {

constexpr int MAX_BUCKETS = 1024;

/* A bit for the hash of each record; a power of 2 of bits. */
struct bloom_t {
  std::vector<uint8_t> map;
  uint64_t mask = 0;

  /* A filter of at least bits bits. */
  void init(size_t bits) {
    const size_t bytes = std::bit_ceil(std::max<size_t>((bits + 7) / 8, 1));
    map.assign(bytes, 0);
    mask = static_cast<uint64_t>(bytes) * 8 - 1;
  }

  /* The bit of a hash: the low 13 bits are the buckets' and the files'. */
  uint64_t pos(uint64_t hval) const { return (hval >> 13) & mask; }

  /* Set the bit of hval. */
  void add(uint64_t hval) {
    const uint64_t p = pos(hval);
    map[p / 8] |= static_cast<uint8_t>(0x80 >> (p % 8));
  }

  /* Whether the bit of hval is set. */
  bool has(uint64_t hval) const {
    const uint64_t p = pos(hval);
    return 0 != (map[p / 8] & (0x80 >> (p % 8)));
  }
};

} // namespace

struct spill_t {
  rfile_registry_ptr_t hold; /* the registry lives while the spill does */
  rfile_registry_t *reg = nullptr;
  /*
   * The buckets, in one vector: one allocation that may fail, so that a
   * spill that is part made is whole as far as it goes, and spill_free
   * can walk it.
   */
  struct bucket_t {
    int id = 0;              /* its file in the registry; 0 for none */
    rfile_t *file = nullptr; /* open while writing */
    uint64_t rows = 0;       /* its records */
  };
  std::vector<bucket_t> bucket;
  uint64_t bytes = 0;
  bool closed = false;
  bloom_t bloom;
  bool has_bloom = false;
};

int spill_open(rfile_registry_t *reg, const spill_options_t &options,
               spill_ptr_t &out) {
  if (options.buckets < 1 || options.buckets > MAX_BUCKETS) {
    return set_error(SM_ERR_INVALID, "spill: {} buckets, not 1 to {}",
                     options.buckets, MAX_BUCKETS);
  }
  spill_ptr_t sp(new spill_t);
  sp->hold = rfile_registry_ref(reg);
  sp->reg = reg;
  sp->bucket.assign(options.buckets, spill_t::bucket_t{});
  if (options.bloom) {
    sp->has_bloom = true;
    sp->bloom.init(options.bloom_bits);
  }
  for (int b = 0; b < options.buckets; b++) {
    if (0 != rfile_new(reg, sp->bucket[b].id)) {
      return -1;
    }
  }
  out = std::move(sp);
  return 0;
}

void spill_freer_t::operator()(spill_t *spill) const { spill_free(spill); }

void spill_free(spill_t *spill) {
  if (nullptr == spill) {
    return;
  }
  for (spill_t::bucket_t &bk : spill->bucket) {
    if (nullptr != bk.file) {
      rfile_close(bk.file, true);
    } else if (0 != bk.id) {
      rfile_drop(spill->reg, bk.id);
    }
  }
  delete spill;
}

int spill_buckets(const spill_t *spill) {
  return static_cast<int>(spill->bucket.size());
}

int spill_emplace(spill_t *spill, uint64_t hval, uint32_t len, void *&dest) {
  if (spill->closed) {
    return set_error(SM_ERR_INVALID, "spill: the writes are over");
  }
  spill_t::bucket_t &bk = spill->bucket[hval % spill->bucket.size()];
  if (nullptr == bk.file && 0 != rfile_open(spill->reg, bk.id, bk.file)) {
    return -1;
  }
  if (0 != rfile_emplace(bk.file, len, hval, dest)) {
    return -1;
  }
  if (spill->has_bloom) {
    spill->bloom.add(hval);
  }
  bk.rows++;
  spill->bytes += len;
  return 0;
}

int spill_put(spill_t *spill, uint64_t hval, std::string_view record) {
  void *dest = nullptr;
  if (record.size() > RFILE_MAX_RECORD) {
    return set_error(SM_ERR_INVALID, "spill: a record of {} bytes",
                     record.size());
  }
  if (0 !=
      spill_emplace(spill, hval, static_cast<uint32_t>(record.size()), dest)) {
    return -1;
  }
  memcpy(dest, record.data(), record.size());
  return 0;
}

int spill_write(spill_t *spill, uint64_t hval, const void *data, size_t n) {
  if (spill->closed) {
    return set_error(SM_ERR_INVALID, "spill: the writes are over");
  }
  spill_t::bucket_t &bk = spill->bucket[hval % spill->bucket.size()];
  if (nullptr == bk.file && 0 != rfile_open(spill->reg, bk.id, bk.file)) {
    return -1;
  }
  if (0 != rfile_write(bk.file, data, n)) {
    return -1;
  }
  if (spill->has_bloom) {
    spill->bloom.add(hval);
  }
  bk.rows++;
  spill->bytes += n;
  return 0;
}

int spill_close(spill_t *spill) {
  int rc = 0;
  for (spill_t::bucket_t &bk : spill->bucket) {
    if (nullptr == bk.file) {
      continue;
    }
    if (0 != rc) {
      // The first failure ends it: a host that refuses a file's growth
      // would be asked again, and an error of its own for each. The rest
      // are discarded, buffers unwritten, and the files deleted.
      rfile_close(bk.file, true);
      bk.id = 0;
    } else if (0 != rfile_close(bk.file, false)) {
      rc = -1;
    }
    bk.file = nullptr;
  }
  spill->closed = true;
  return rc;
}

int spill_rfile_id(const spill_t *spill, int bucket) {
  return spill->bucket[bucket].id;
}

uint64_t spill_rows(const spill_t *spill, int bucket) {
  return spill->bucket[bucket].rows;
}

uint64_t spill_rows(const spill_t *spill) {
  uint64_t n = 0;
  for (const spill_t::bucket_t &bk : spill->bucket) {
    n += bk.rows;
  }
  return n;
}

uint64_t spill_bytes(const spill_t *spill) { return spill->bytes; }

bool spill_can_ignore(const spill_t *spill, uint64_t hval) {
  return spill->has_bloom && !spill->bloom.has(hval);
}

} // namespace sm0
