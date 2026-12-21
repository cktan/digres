/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * hll.cc -- HyperLogLog's state, estimate and packed form (ty_hll.h).
 */
#include <math.h>
#include <string.h>

#include "error.h"
#include "ty_hll.h"

/*
 * Make the registers, and alpha times their number squared: alpha corrects
 * the bias of the raw estimate, by the paper's table for 16, 32 and 64
 * registers and its formula for more.
 */
int ty_hll_init(ty_hll_t *h, int width) {
  if (width < 4 || width > 16) {
    return ty_internal::set_error(
        TY_ERR_INVALID, "bit width must be between 4 and 16 inclusive");
  }
  size_t m = (size_t)1 << width;
  uint8_t *reg = (uint8_t *)ty_alloc(m);

  if (nullptr == reg) {
    return ty_internal::set_error(TY_ERR_NOMEM, "out of memory");
  }
  memset(reg, 0, m);
  double alpha = 16 == m   ? 0.673
                 : 32 == m ? 0.697
                 : 64 == m ? 0.709
                           : 0.7213 / (1.0 + 1.079 / m);

  h->width = (uint8_t)width;
  h->nreg = m;
  h->alpha_mm = alpha * m * m;
  h->reg = reg;
  return 0;
}

/* The fewest registers whose error 1.04 / sqrt(m) is below error. */
int ty_hll_init_error(ty_hll_t *h, double error) {
  int width = 4;

  while (width < 16 && !(1.04 / sqrt((double)((size_t)1 << width)) < error)) {
    width++;
  }
  return ty_hll_init(h, width);
}

/* Free the registers. */
void ty_hll_free(ty_hll_t *h) {
  ty_free(h->reg);
  h->reg = nullptr;
}

/*
 * Estimate the distinct values.
 * 1. The raw estimate is alpha m^2 over the sum of 2^-r of the registers,
 *    summed in their order, as PostgreSQL's is.
 * 2. Below 5/2 m, with a register still 0, count by the registers at 0:
 *    m ln(m / zeros).
 * 3. Above 2^32 / 30, correct for the collisions of 32-bit hashes:
 *    -2^32 ln(1 - E / 2^32).
 */
double ty_hll_estimate(const ty_hll_t *h) {
  const double two32 = 4294967296.0;
  double sum = 0.0;

  for (size_t i = 0; i < h->nreg; i++) {
    sum += 1.0 / ldexp(1.0, h->reg[i]);
  }
  double e = h->alpha_mm / sum;

  if (e <= 2.5 * h->nreg) {
    size_t zeros = 0;

    for (size_t i = 0; i < h->nreg; i++) {
      zeros += 0 == h->reg[i];
    }
    if (0 != zeros) {
      e = h->nreg * log((double)h->nreg / zeros);
    }
  } else if (e > (1.0 / 30.0) * two32) {
    e = -two32 * log(1.0 - e / two32);
  }
  return e;
}

namespace {

/* The first byte's bit of the form with every register. */
constexpr uint8_t pack_dense = 0x80;

/* The bits of a packed register: a width of 4 or more has ranks to 29. */
constexpr int rank_bits = 5;
constexpr unsigned rank_mask = (1u << rank_bits) - 1;

/* The packed state is not one ty_hll_pack wrote; returns -1. */
int bad_pack() {
  return ty_internal::set_error(TY_ERR_CORRUPT, "bad packed HyperLogLog");
}

} // namespace

/* Pack the registers; see ty_hll.h. */
size_t ty_hll_pack(const ty_hll_t *h, uint8_t *out) {
  if (h->width > TY_HLL_PACK_WIDTH) {
    return 0;
  }
  size_t used = 0;

  for (size_t i = 0; i < h->nreg; i++) {
    used += 0 != h->reg[i];
  }
  const size_t dense = TY_HLL_PACK_MAX(h->width);

  // 1. The registers not 0 alone, if that is smaller.
  if (1 + 2 * used < dense) {
    uint8_t *p = out;

    *p++ = h->width;
    for (size_t i = 0; i < h->nreg; i++) {
      if (0 != h->reg[i]) {
        const unsigned v = (unsigned)(i << rank_bits) | h->reg[i];

        *p++ = (uint8_t)(v >> 8);
        *p++ = (uint8_t)v;
      }
    }
    return (size_t)(p - out);
  }
  // 2. Else every register.
  memset(out, 0, dense);
  out[0] = h->width | pack_dense;
  for (size_t i = 0; i < h->nreg; i++) {
    const size_t bit = i * rank_bits;
    const unsigned v = (unsigned)h->reg[i] << (bit % 8);

    out[1 + bit / 8] |= (uint8_t)v;
    if (0 != v >> 8) {
      out[2 + bit / 8] |= (uint8_t)(v >> 8);
    }
  }
  return dense;
}

/*
 * Merge a packed state; see ty_hll.h.
 * 1. Check the width, the length, and each register, before h changes.
 * 2. Raise each register of h to the packed one.
 */
int ty_hll_merge(ty_hll_t *h, const uint8_t *in, size_t n) {
  if (0 == n || h->width > TY_HLL_PACK_WIDTH ||
      h->width != (in[0] & ~pack_dense)) {
    return bad_pack();
  }
  const unsigned rank_max = 33 - h->width;

  if (0 == (in[0] & pack_dense)) {
    // Pairs: an index past the last one's, and a rank.
    if (0 == n % 2) {
      return bad_pack();
    }
    long last = -1;

    for (size_t p = 1; p < n; p += 2) {
      const unsigned v = (unsigned)in[p] << 8 | in[p + 1];
      const unsigned rank = v & rank_mask;
      const long index = v >> rank_bits;

      if (index <= last || (size_t)index >= h->nreg || 0 == rank ||
          rank > rank_max) {
        return bad_pack();
      }
      last = index;
    }
    for (size_t p = 1; p < n; p += 2) {
      const unsigned v = (unsigned)in[p] << 8 | in[p + 1];
      uint8_t *reg = &h->reg[v >> rank_bits];
      const uint8_t rank = (uint8_t)(v & rank_mask);

      *reg = rank > *reg ? rank : *reg;
    }
    return 0;
  }
  if (TY_HLL_PACK_MAX(h->width) != n) {
    return bad_pack();
  }
  // Every register: it may end in the byte after the one it begins in.
  auto rank_at = [&](size_t i) -> uint8_t {
    const size_t bit = i * rank_bits;
    unsigned v = in[1 + bit / 8];

    if (bit % 8 + rank_bits > 8) {
      v |= (unsigned)in[2 + bit / 8] << 8;
    }
    return (uint8_t)(v >> (bit % 8) & rank_mask);
  };
  for (size_t i = 0; i < h->nreg; i++) {
    if (rank_at(i) > rank_max) {
      return bad_pack();
    }
  }
  for (size_t i = 0; i < h->nreg; i++) {
    const uint8_t rank = rank_at(i);

    h->reg[i] = rank > h->reg[i] ? rank : h->reg[i];
  }
  return 0;
}
