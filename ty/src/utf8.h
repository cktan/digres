// Copyright (c) 2026 CK Tan
// SPDX-License-Identifier: MIT

/*
 * utf8.h -- the length of a UTF-8 character, for the files of ty that walk
 * text.
 */
#ifndef TY_UTF8_H
#define TY_UTF8_H

#include <stddef.h>

namespace ty_internal {

/* The bytes of the character that b begins; 1 if b begins none. */
inline size_t utf8_len(unsigned char b) {
  return b < 0x80             ? 1
         : (b & 0xe0) == 0xc0 ? 2
         : (b & 0xf0) == 0xe0 ? 3
         : (b & 0xf8) == 0xf0 ? 4
                              : 1;
}

} // namespace ty_internal

#endif /* TY_UTF8_H */
