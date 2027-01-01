/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fptext.cc -- the text of a float, free of the locale (fptext.h).
 */
#include "fptext.h"

#include <errno.h>

#include <limits>
#include <system_error>

namespace {

/* True for a byte that a number's text may have, its names included. */
bool is_number_char(char c) {
  char lower = (char)(c | 0x20);

  return (c >= '0' && c <= '9') || '.' == c || (lower >= 'a' && lower <= 'z') ||
         '-' == c || '+' == c || '(' == c || ')' == c || '_' == c;
}

/* True if a hexadecimal number may begin at s, after its 0x. */
bool begins_hex(const char *s) {
  char lower = (char)(*s | 0x20);

  return (*s >= '0' && *s <= '9') || '.' == *s ||
         (lower >= 'a' && lower <= 'f');
}

/*
 * strtod() of the C locale, for a float of type T, by from_chars().
 * 1. Take the sign: from_chars() takes no +, and a second sign is no number.
 * 2. Find a bound for from_chars(), which does not stop at a NUL. It is the
 *    end of the bytes a number may have, not of the text: a caller reads
 *    many numbers from one long text.
 * 3. Read what follows 0x as hexadecimal. If nothing does, the number is
 *    the 0 before the x.
 * 4. Else read a decimal, or a name.
 * 5. Set errno as strtod() does.
 */
template <typename T> T read_fp(const char *s, char **end) {
  const char *p = s;
  const char *last;
  bool neg = '-' == *s;
  T v = 0;
  std::from_chars_result r{s, std::errc::invalid_argument};

  // 1. Take the sign.
  if (neg || '+' == *s) {
    p++;
  }
  *end = (char *)s;
  if ('-' == *p) {
    return 0;
  }
  // 2. Find a bound.
  for (last = p; is_number_char(*last); last++) {
  }
  // 3. Read what follows 0x as hexadecimal.
  if ('0' == p[0] && 'x' == (p[1] | 0x20) && begins_hex(p + 2)) {
    r = std::from_chars(p + 2, last, v, std::chars_format::hex);
  }
  // 4. Else read a decimal, or a name.
  if (std::errc::invalid_argument == r.ec) {
    r = std::from_chars(p, last, v);
  }
  if (std::errc::invalid_argument == r.ec) {
    return 0;
  }
  // 5. Set errno as strtod() does.
  *end = (char *)r.ptr;
  if (std::errc::result_out_of_range == r.ec) {
    errno = ERANGE;
    return 0;
  }
  if (0 != v && v < std::numeric_limits<T>::min()) {
    errno = ERANGE;
  }
  return neg ? -v : v;
}

} // namespace

/* strtod() of the C locale. */
double ty_internal::read_fp64(const char *s, char **end) {
  return read_fp<double>(s, end);
}

/* strtof() of the C locale. */
float ty_internal::read_fp32(const char *s, char **end) {
  return read_fp<float>(s, end);
}

/* printf's %.*e, %.*f or %.*g of the C locale. */
size_t ty_internal::write_fp64(char *buf, size_t size, double v,
                               std::chars_format fmt, int prec) {
  std::to_chars_result r = std::to_chars(buf, buf + size - 1, v, fmt, prec);

  if (std::errc() != r.ec) {
    buf[0] = '\0';
    return 0;
  }
  *r.ptr = '\0';
  return (size_t)(r.ptr - buf);
}
