/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fptext.h -- the text of a float, read and written as strtod() and
 * printf() do in the C locale, whatever the locale of the process is. ty
 * calls these, and never strtod(), strtof(), or printf with %e, %f or %g.
 */
#ifndef TY_SRC_FPTEXT_H
#define TY_SRC_FPTEXT_H

#include <stddef.h>

#include <charconv>

namespace ty_internal {

/*
 * strtod() and strtof() of the C locale, for a text that does not begin
 * with a space. *end is where the number stops, or s if there is none.
 * They set errno to ERANGE for a number that overflows or underflows, which
 * then reads as 0, and for a subnormal one, which is returned.
 */
double read_fp64(const char *s, char **end);
float read_fp32(const char *s, char **end);

/*
 * Write v at prec places into buf, with a NUL, as printf's %.*e (fmt is
 * scientific), %.*f (fixed) or %.*g (general) does. Returns the length, or
 * 0 and an empty text if size is too small.
 */
size_t write_fp64(char *buf, size_t size, double v, std::chars_format fmt,
                  int prec);

} // namespace ty_internal

#endif /* TY_SRC_FPTEXT_H */
