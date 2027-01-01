/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fptext.cc -- the text of a float, free of the locale (fptext.h).
 */
#include "fptext.h"

#include <errno.h>
#include <locale.h>
#include <math.h>
#include <stdlib.h>

#include <limits>
#include <system_error>

namespace {

/*
 * The C locale. It is built into glibc: this allocates nothing, and cannot
 * fail. It is made at the first use, which can come before main(), from a
 * global initializer of another file. The threads that wait for the static
 * can find errno set after it, so errno is put back.
 */
locale_t c_locale() {
  int before = errno;
  static const locale_t loc = newlocale(LC_ALL_MASK, "C", (locale_t)0);

  errno = before;
  return loc;
}

/* The end of the decimal number at p, which has no sign; p if there is none. */
const char *decimal_end(const char *p) {
  auto skip_digits = [&p] {
    while (*p >= '0' && *p <= '9') {
      p++;
    }
  };

  skip_digits();
  if ('.' == *p) {
    p++;
    skip_digits();
  }
  if ('e' == (*p | 0x20)) {
    p++;
    if ('-' == *p || '+' == *p) {
      p++;
    }
    skip_digits();
  }
  return p;
}

/*
 * strtod() of the C locale, for a float of type T; STRTO_L is strtod_l or
 * strtof_l. from_chars() is the faster, and STRTO_L knows the rest.
 * 1. Take the sign: from_chars() takes no +.
 * 2. Read a decimal by from_chars(), up to its end: from_chars() does not
 *    stop at a NUL, and a caller reads many numbers from one long text.
 *    Skip this for 0x, which would read as the 0 before the x.
 * 3. Take the value if it is 0 or above the smallest normal number.
 * 4. Else leave the text to STRTO_L: a hexadecimal number, a name, the
 *    payload of a NaN, no number, and ERANGE, which depends on how the
 *    number was rounded.
 */
template <typename T, T (*STRTO_L)(const char *, char **, locale_t)>
T read_fp(const char *s, char **end) {
  bool neg = '-' == *s;
  const char *p = neg || '+' == *s ? s + 1 : s;

  if (!('0' == p[0] && 'x' == (p[1] | 0x20))) {
    T v = 0;
    std::from_chars_result r = std::from_chars(p, decimal_end(p), v);

    if (std::errc() == r.ec && (0 == v || v > std::numeric_limits<T>::min())) {
      *end = (char *)r.ptr;
      return neg ? -v : v;
    }
  }
  // A NaN sets no errno. glibc before 2.41 sets ERANGE for a payload that
  // is too large (its bug 32045), and the caller would refuse the text.
  int before = errno;
  T v = STRTO_L(s, end, c_locale());

  if (isnan(v)) {
    errno = before;
  }
  return v;
}

} // namespace

/* strtod() of the C locale. */
double ty_internal::read_fp64(const char *s, char **end) {
  return read_fp<double, strtod_l>(s, end);
}

/* strtof() of the C locale. */
float ty_internal::read_fp32(const char *s, char **end) {
  return read_fp<float, strtof_l>(s, end);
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
