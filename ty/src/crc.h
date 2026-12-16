/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * crc.h -- CRC32C, the Castagnoli polynomial, the checksum of a chunk
 * (ty_chunk.h), and the ways crc.cc computes it, for it and its tests.
 */
#ifndef TY_SRC_CRC_H
#define TY_SRC_CRC_H

#include <stddef.h>
#include <stdint.h>

namespace ty_internal {

/*
 * Extend crc, the CRC32C of what came before, over n bytes at p, as
 * crc32c_fn does. A first call passes 0.
 */
uint32_t crc32c(uint32_t crc, const void *p, size_t n);

/* Extend crc over n bytes at p, as crc32c does. */
using crc32c_fn = uint32_t (*)(uint32_t crc, const void *p, size_t n);

/* By a table of 256 entries, a byte at a time. */
uint32_t crc32c_by_table(uint32_t crc, const void *p, size_t n);

/*
 * By this machine's CRC32C instruction, 8 bytes at a time: nullptr if
 * it has none, or the compiler none for it.
 */
crc32c_fn crc32c_by_cpu();

} // namespace ty_internal

#endif /* TY_SRC_CRC_H */
