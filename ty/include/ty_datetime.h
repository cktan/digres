/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * ty_datetime.h -- the calendar and the arithmetic of date, time and
 * timestamp (without a time zone). The cases and the errors follow
 * PostgreSQL's datetime.c, date.c and timestamp.c.
 *
 * A date is an int32 count of days since 2000-01-01; a time is an int64
 * count of microseconds since midnight; a timestamp is an int64 count of
 * microseconds since 2000-01-01 00:00. The smallest and the largest value of
 * a date and of a timestamp are minus and plus infinity.
 *
 * A year in a ty_tm_t is PostgreSQL's: 1 is 1 AD, 0 is 1 BC, -1 is 2 BC.
 * The text of these types depends on DateStyle and the time zone, and is the
 * host's.
 *
 * A call that can fail returns 0, or -1 with the thread's error set, whose
 * message is PostgreSQL's: TY_ERR_RANGE for a value out of range, and
 * TY_ERR_INVALID for a field that is out of its range.
 */
#ifndef TY_DATETIME_H
#define TY_DATETIME_H

#include <stddef.h>
#include <stdint.h>

#include "ty.h"
#include "ty_interval.h"

#define TY_POSTGRES_EPOCH_JDATE 2451545 /* the Julian day of 2000-01-01 */
#define TY_USECS_PER_HOUR INT64_C(3600000000)
#define TY_USECS_PER_MINUTE INT64_C(60000000)
#define TY_USECS_PER_SEC INT64_C(1000000)

#define TY_DATE_NOBEGIN INT32_MIN
#define TY_DATE_NOEND INT32_MAX
#define TY_TIMESTAMP_NOBEGIN INT64_MIN
#define TY_TIMESTAMP_NOEND INT64_MAX

/* The smallest and the largest value a timestamp may have, and a date. */
#define TY_MIN_TIMESTAMP INT64_C(-211813488000000000)
#define TY_END_TIMESTAMP INT64_C(9223371331200000000)
#define TY_MIN_DATE (-2451545)
#define TY_END_DATE (2147483494 - 2451545)

static inline int ty_date_finite(int32_t d) {
  return d != TY_DATE_NOBEGIN && d != TY_DATE_NOEND;
}
static inline int ty_date_valid(int32_t d) {
  return TY_MIN_DATE <= d && d < TY_END_DATE;
}
static inline int ty_timestamp_finite(int64_t t) {
  return t != TY_TIMESTAMP_NOBEGIN && t != TY_TIMESTAMP_NOEND;
}
static inline int ty_timestamp_valid(int64_t t) {
  return TY_MIN_TIMESTAMP <= t && t < TY_END_TIMESTAMP;
}

/* Broken-down time: the fields of PostgreSQL's pg_tm that these use. */
typedef struct ty_tm_t {
  int32_t year, mon, mday, hour, min, sec;
} ty_tm_t;

/* The calendar: the Julian day of a date, and back; the weekday (0 Sunday). */
int ty_date2j(int year, int mon, int mday);
void ty_j2date(int jd, int *year, int *mon, int *mday);
int ty_j2day(int jd);
static inline int ty_isleap(int y) {
  return (y % 4) == 0 && ((y % 100) != 0 || (y % 400) == 0);
}

/* The days in a month (1 to 12) of a year. */
int ty_days_in_month(int year, int mon);

/*
 * date: a day number from a year, a month and a day, as make_date does:
 * a negative year is BC, and year 0 is no year. A field out of its range
 * is TY_ERR_INVALID ("date field value out of range: Y-M-D"); a date that
 * is out of the range of dates is TY_ERR_RANGE ("date out of range: Y-M-D").
 */
int ty_date_make(int32_t year, int32_t mon, int32_t mday, int32_t *out);

/*
 * timestamp: from the fields, as make_timestamp does: the date as make_date
 * reads it, and the time as make_time (the seconds a float, rounded to a
 * microsecond). The errors are those of make_timestamp, which words the year
 * as given: TY_ERR_INVALID for a field out of its range, TY_ERR_RANGE for a
 * date or a timestamp that does not fit ("timestamp out of range: Y-M-D
 * H:M:S").
 */
int ty_timestamp_make(int32_t year, int32_t mon, int32_t mday, int32_t hour,
                      int32_t min, double sec, int64_t *out);

/*
 * date + days and date - days; infinity stays. TY_ERR_RANGE ("date out of
 * range") otherwise. In line, as a date is used in hot loops; the errors are
 * recorded out of line.
 */
int ty_date_range_error(void);
int ty_date_infinite_error(void);

static inline int ty_date_add_days(int32_t d, int32_t days, int32_t *out) {
  int32_t r;

  if (!ty_date_finite(d)) {
    *out = d;
    return 0;
  }
  if (TY_UNLIKELY(__builtin_add_overflow(d, days, &r) || !ty_date_valid(r))) {
    return ty_date_range_error();
  }
  *out = r;
  return 0;
}

static inline int ty_date_sub_days(int32_t d, int32_t days, int32_t *out) {
  int32_t r;

  if (!ty_date_finite(d)) {
    *out = d;
    return 0;
  }
  if (TY_UNLIKELY(__builtin_sub_overflow(d, days, &r) || !ty_date_valid(r))) {
    return ty_date_range_error();
  }
  *out = r;
  return 0;
}

/* date - date, in days; an infinite date is TY_ERR_RANGE. */
static inline int ty_date_diff(int32_t a, int32_t b, int32_t *out) {
  if (TY_UNLIKELY(!ty_date_finite(a) || !ty_date_finite(b))) {
    return ty_date_infinite_error();
  }
  *out = (int32_t)((uint32_t)a - (uint32_t)b);
  return 0;
}

/*
 * time: from hours, minutes and seconds (a float, rounded to a microsecond)
 * as make_time does; a field out of range is TY_ERR_INVALID. time_make_usec
 * is the same with the seconds as microseconds.
 */
int ty_time_make(int32_t hour, int32_t min, double sec, int64_t *out);
int ty_time_overflows(int hour, int min, int sec, int32_t fsec);

/* The error of time + or - an infinite interval: cold, out of line. */
int ty_time_interval_error(bool sub);

/* t reduced to within a day, as PostgreSQL does it. */
static inline int64_t ty_time_wrap_day(int64_t t) {
  t -= t / INT64_C(86400000000) * INT64_C(86400000000);
  if (t < 0) {
    t += INT64_C(86400000000);
  }
  return t;
}

/*
 * time + interval and time - interval, wrapping at midnight. Only the
 * microseconds of the interval count; an infinite one is an error. The sum
 * wraps in two's complement, as PostgreSQL's does.
 */
static inline int ty_time_add_interval(int64_t t, const ty_interval_t *span,
                                       int64_t *out) {
  if (TY_UNLIKELY(ty_interval_not_finite(span))) {
    return ty_time_interval_error(0);
  }
  *out = ty_time_wrap_day((int64_t)((uint64_t)t + (uint64_t)span->time));
  return 0;
}
static inline int ty_time_sub_interval(int64_t t, const ty_interval_t *span,
                                       int64_t *out) {
  if (TY_UNLIKELY(ty_interval_not_finite(span))) {
    return ty_time_interval_error(1);
  }
  *out = ty_time_wrap_day((int64_t)((uint64_t)t - (uint64_t)span->time));
  return 0;
}

/* time - time, as an interval of microseconds. */
void ty_time_diff(int64_t a, int64_t b, ty_interval_t *out);

/*
 * A timestamp as broken-down time: TY_ERR_RANGE if its day is not a
 * Julian day that fits (fsec is the microseconds of the second); and back,
 * with the range check of a timestamp.
 */
int ty_timestamp_to_tm(int64_t ts, ty_tm_t *tm, int32_t *fsec);
int ty_tm_to_timestamp(const ty_tm_t *tm, int32_t fsec, int64_t *out);

/* timestamp + interval and - interval: the months first, then the days. */
int ty_timestamp_add_interval(int64_t ts, const ty_interval_t *span,
                              int64_t *out);
int ty_timestamp_sub_interval(int64_t ts, const ty_interval_t *span,
                              int64_t *out);

/* timestamp - timestamp, as an interval with the hours justified. */
int ty_timestamp_diff(int64_t a, int64_t b, ty_interval_t *out);

/*
 * time with time zone: the time of day in microseconds, and the zone as
 * seconds west of Greenwich (PostgreSQL's sign). Its arithmetic with an
 * interval is that of time (ty_time_add_interval), the zone kept.
 */
typedef struct ty_timetz_t {
  int64_t time;
  int32_t zone;
} ty_timetz_t;

/*
 * The order of two dates, two times or two timestamps: -1, 0 or 1. Each is
 * an integer (days, microseconds of the day, microseconds since 2000), and
 * the infinities of a date and a timestamp are its least and greatest
 * values, so they order as the integers do.
 */
static inline int ty_date_cmp(int32_t a, int32_t b) {
  return (a > b) - (a < b);
}

static inline int ty_time_cmp(int64_t a, int64_t b) {
  return (a > b) - (a < b);
}

static inline int ty_timestamp_cmp(int64_t a, int64_t b) {
  return (a > b) - (a < b);
}

/*
 * The order of two timetz: by the time in UTC, then by the zone, so that
 * two are equal only if the time and the zone are.
 */
static inline int ty_timetz_cmp(const ty_timetz_t *a, const ty_timetz_t *b) {
  int64_t t1 = a->time + (int64_t)a->zone * 1000000;
  int64_t t2 = b->time + (int64_t)b->zone * 1000000;

  if (t1 != t2) {
    return t1 > t2 ? 1 : -1;
  }
  return (a->zone > b->zone) - (a->zone < b->zone);
}

/*
 * The hash of a timetz: PostgreSQL's, the hash of the time and the hash of
 * the zone folded together by xor. The low 32 bits of the hash with seed 0
 * are the standard 32-bit hash.
 */
uint64_t ty_timetz_hash(const ty_timetz_t *a, uint64_t seed);

/*
 * Whether val is within offset of base, for a window frame of RANGE offsets
 * of a time (r is the answer). Only the time of the offset is used, and a
 * negative one is TY_ERR_INVALID. The sum does not wrap at midnight.
 */
int ty_time_in_range(int64_t val, int64_t base, const ty_interval_t *offset,
                     bool sub, bool less, int *r);
int ty_timetz_in_range(const ty_timetz_t *val, const ty_timetz_t *base,
                       const ty_interval_t *offset, bool sub, bool less,
                       int *r);

/*
 * date to timestamp: midnight. The infinities map to the infinities. A date
 * from 294277-01-01 on has no timestamp: if overflow is not NULL, the
 * timestamp is infinity and *overflow is 1 (for a compare); else it is
 * TY_ERR_RANGE ("date out of range for timestamp").
 */
#define TY_TIMESTAMP_END_JULIAN 109203528 /* date2j(294277, 1, 1) */
int ty_date_to_ts_error(void);
static inline int ty_date_to_timestamp(int32_t d, int64_t *out, int *overflow) {
  if (overflow) {
    *overflow = 0;
  }
  if (!ty_date_finite(d)) {
    *out = d == TY_DATE_NOBEGIN ? TY_TIMESTAMP_NOBEGIN : TY_TIMESTAMP_NOEND;
    return 0;
  }
  if (TY_UNLIKELY(d >= TY_TIMESTAMP_END_JULIAN - TY_POSTGRES_EPOCH_JDATE)) {
    if (overflow) {
      *overflow = 1;
      *out = TY_TIMESTAMP_NOEND;
      return 0;
    }
    return ty_date_to_ts_error();
  }
  *out = (int64_t)d * (TY_USECS_PER_HOUR * 24);
  return 0;
}

/*
 * date and timetz to timestamptz (datetimetz_timestamptz): the instant of the
 * date and the time of day in the timetz's own zone. An infinite date is the
 * matching infinity. A result out of range, or a date from 294277-01-01 on,
 * is -1 with TY_ERR_RANGE and "date out of range for timestamp". In line, as
 * a row of a scan asks for it.
 */
static inline int
ty_datetimetz_to_timestamptz(int32_t date, const ty_timetz_t *t, int64_t *out) {
  int64_t result;

  if (!ty_date_finite(date)) {
    *out = date == TY_DATE_NOBEGIN ? TY_TIMESTAMP_NOBEGIN : TY_TIMESTAMP_NOEND;
    return 0;
  }
  /* the date's range is wider than the timestamp's: only the top is checked */
  if (TY_UNLIKELY(date >= TY_TIMESTAMP_END_JULIAN - TY_POSTGRES_EPOCH_JDATE)) {
    return ty_date_to_ts_error();
  }
  result = (int64_t)date * (TY_USECS_PER_HOUR * 24) + t->time +
           (int64_t)t->zone * TY_USECS_PER_SEC;
  /* the zone can take the result out of the timestamp's range */
  if (TY_UNLIKELY(!ty_timestamp_valid(result))) {
    return ty_date_to_ts_error();
  }
  *out = result;
  return 0;
}

/*
 * timestamp to date and to time of day, and a date and a time to a timestamp.
 * The infinities of a timestamp are the infinities of a date (a time has
 * none: the caller makes it null). TY_ERR_RANGE if a timestamp is out of
 * range.
 */
int ty_timestamp_to_date(int64_t ts, int32_t *out);
int ty_timestamp_to_time(int64_t ts, int64_t *out);
int ty_datetime_to_timestamp(int32_t date, int64_t time, int64_t *out);

/*
 * An interval to a time of day: the part of the days, 0 to a day; the months
 * and days are dropped. An infinite interval is TY_ERR_RANGE.
 */
int ty_interval_to_time_error(void);
static inline int ty_interval_to_time(const ty_interval_t *iv, int64_t *out) {
  int64_t r;

  if (TY_UNLIKELY(ty_interval_not_finite(iv))) {
    return ty_interval_to_time_error();
  }
  r = iv->time % (TY_USECS_PER_HOUR * 24);
  if (r < 0) {
    r += TY_USECS_PER_HOUR * 24;
  }
  *out = r;
  return 0;
}

/*
 * The ISO 8601 week of a date: the week number, the year the week is in, the
 * day of that year, and the Julian day of the first day of a week of a year.
 */
int ty_date2isoweek(int year, int mon, int mday);
int ty_date2isoyear(int year, int mon, int mday);
int ty_date2isoyearday(int year, int mon, int mday);
int ty_isoweek2j(int year, int week);
void ty_isoweek2date(int woy, int *year, int *mon, int *mday);

/*
 * A unit of time. The values are PostgreSQL's (its DTK_ codes). The type under
 * the enum is fixed, so the code of a word that is no unit of a type, such as
 * "now", is a value of it too, which each call refuses.
 */
typedef enum ty_unit_t : int {
  TY_UNIT_TZ = 4,
  TY_UNIT_EPOCH = 11,
  TY_UNIT_SECOND = 18,
  TY_UNIT_MINUTE = 19,
  TY_UNIT_HOUR = 20,
  TY_UNIT_DAY = 21,
  TY_UNIT_WEEK = 22,
  TY_UNIT_MONTH = 23,
  TY_UNIT_QUARTER = 24,
  TY_UNIT_YEAR = 25,
  TY_UNIT_DECADE = 26,
  TY_UNIT_CENTURY = 27,
  TY_UNIT_MILLENNIUM = 28,
  TY_UNIT_MILLISEC = 29,
  TY_UNIT_MICROSEC = 30,
  TY_UNIT_JULIAN = 31,
  TY_UNIT_DOW = 32,
  TY_UNIT_DOY = 33,
  TY_UNIT_TZ_HOUR = 34,
  TY_UNIT_TZ_MINUTE = 35,
  TY_UNIT_ISOYEAR = 36,
  TY_UNIT_ISODOW = 37,
} ty_unit_t;

/*
 * A unit of time as a word of the host's SQL: 1 and the unit if the
 * lower-case word is one, 0 if it is not.
 */
int ty_datetime_unit(const char *lowtoken, ty_unit_t *code);

/*
 * date_trunc of a timestamp: the timestamp cut at a unit (see above). An
 * infinite timestamp is returned as it is for a unit it can be cut at; a
 * code that is no unit of a timestamp (dow, epoch, ...) is TY_ERR_INVALID
 * ("unit not supported"). A result out of range is TY_ERR_RANGE.
 */
int ty_timestamp_trunc(ty_unit_t code, int64_t ts, int64_t *out);

/*
 * The cut of broken-down time, with its microseconds, at a unit: what
 * ty_timestamp_trunc does to the fields, for a caller that has them (a
 * timestamptz in a zone). An unsupported unit is TY_ERR_INVALID.
 */
int ty_tm_trunc(ty_unit_t code, ty_tm_t *tm, int32_t *fsec);

/*
 * date_trunc of an interval: cut at a unit as ty_timestamp_trunc does. A
 * week, and a code that is no unit of an interval, is TY_ERR_INVALID
 * ("unit not supported"); a result out of range is TY_ERR_RANGE.
 */
int ty_interval_trunc(ty_unit_t code, const ty_interval_t *iv,
                      ty_interval_t *out);

/*
 * The SQL OVERLAPS operator on two periods. A null end is a null pointer.
 * The answer is 1 (true), 0 (false) or 2 (null: it cannot be told), by the
 * SQL standard, which gives a result for some inputs that have nulls.
 * Timestamp and time compare as int64; timetz as ty_timetz_cmp.
 */
int ty_overlaps_i64(const int64_t *ts1, const int64_t *te1, const int64_t *ts2,
                    const int64_t *te2);
int ty_overlaps_timetz(const ty_timetz_t *ts1, const ty_timetz_t *te1,
                       const ty_timetz_t *ts2, const ty_timetz_t *te2);

/*
 * date_bin: the start of the bin of timestamp, of stride, from origin. The
 * errors are TY_ERR_RANGE with PostgreSQL's message, and for a stride with
 * months, TY_ERR_INVALID ("timestamps cannot be binned into intervals
 * containing months or years").
 */
int ty_timestamp_bin_error(const ty_interval_t *stride, int64_t ts,
                           int64_t origin); /* cold: says which error */
static inline int ty_timestamp_bin(const ty_interval_t *stride, int64_t ts,
                                   int64_t origin, int64_t *out) {
  int64_t stride_usecs, tm_diff, tm_modulo, result;

  if (!ty_timestamp_finite(ts)) {
    *out = ts;
    return 0;
  }
  /* the rare cases, and every error, are in the cold function */
  if (TY_UNLIKELY(
          !ty_timestamp_finite(origin) || ty_interval_not_finite(stride) ||
          stride->month != 0 ||
          __builtin_mul_overflow((int64_t)stride->day, TY_USECS_PER_HOUR * 24,
                                 &stride_usecs) ||
          __builtin_add_overflow(stride_usecs, stride->time, &stride_usecs) ||
          stride_usecs <= 0 || __builtin_sub_overflow(ts, origin, &tm_diff))) {
    return ty_timestamp_bin_error(stride, ts, origin);
  }
  tm_modulo = tm_diff % stride_usecs;
  result = origin + (tm_diff - tm_modulo);
  /* round toward minus infinity: this can overflow */
  if (tm_modulo < 0) {
    if (TY_UNLIKELY(__builtin_sub_overflow(result, stride_usecs, &result) ||
                    !ty_timestamp_valid(result))) {
      return ty_timestamp_bin_error(stride, ts, origin);
    }
  }
  *out = result;
  return 0;
}

/*
 * to_timestamp(seconds): the instant that many seconds after 1970, rounded
 * to a microsecond; an infinity is that of timestamptz. TY_ERR_INVALID if
 * seconds is not a number, TY_ERR_RANGE if it is out of range.
 */
int ty_timestamptz_from_epoch_error(double seconds); /* cold: which error */
static inline int ty_timestamptz_from_epoch(double seconds, int64_t *out) {
  const double day = 86400.0;
  const int unix_epoch_jdate = 2440588; /* the Julian day of 1970-01-01 */
  int64_t t;

  if (TY_UNLIKELY(__builtin_isinf(seconds))) {
    *out = seconds < 0 ? TY_TIMESTAMP_NOBEGIN : TY_TIMESTAMP_NOEND;
    return 0;
  }
  /* a NaN is not in the range either */
  if (TY_UNLIKELY(
          !(seconds >= day * -unix_epoch_jdate &&
            seconds < day * (TY_TIMESTAMP_END_JULIAN - unix_epoch_jdate)))) {
    return ty_timestamptz_from_epoch_error(seconds);
  }
  /* from 1970 to 2000, and to microseconds; the rounding may pass the end */
  t = (int64_t)__builtin_rint(
      (seconds - day * (TY_POSTGRES_EPOCH_JDATE - unix_epoch_jdate)) *
      1000000.0);
  if (TY_UNLIKELY(!ty_timestamp_valid(t))) {
    return ty_timestamptz_from_epoch_error(seconds);
  }
  *out = t;
  return 0;
}

/*
 * age(a, b) of two timestamps: the years, months, days and time from b to a,
 * the borrow of a month taking the days of the month of the earlier one.
 */
int ty_timestamp_age(int64_t a, int64_t b, ty_interval_t *out);

/*
 * The core of age: the symbolic difference of two broken-down times, from
 * the first and the second, with neg set if the first instant is the
 * earlier. TY_ERR_RANGE if the interval does not fit.
 */
int ty_age_of_fields(const ty_tm_t *tm1, int32_t fsec1, const ty_tm_t *tm2,
                     int32_t fsec2, bool neg, ty_interval_t *out);

/*
 * extract and date_part. A unit is a word as PostgreSQL knows it, in lower
 * case; ty_datetime_part_unit gives 1 for a unit, 2 for a reserved word
 * (such as epoch), and 0 for a word that is not known. With epoch_only
 * (interval and time), a reserved word that is not epoch is 0.
 */
int ty_datetime_part_unit(const char *lowtoken, bool epoch_only,
                          ty_unit_t *code);
/* The same, from the tables of words only (the tests compare the two). */
int ty_datetime_part_unit_slow(const char *lowtoken, bool epoch_only,
                               ty_unit_t *code);

/*
 * The result of a part, as the exact value and as a float8. The value is by
 * kind:
 *   TY_PART_INT     num
 *   TY_PART_SCALED  num / 10^scale (scale is 3 or 6)
 *   TY_PART_SUM     num2 + num / 10^6
 *   TY_PART_JULIAN  num2 + num / 86400000000
 * f is what date_part (float8) gives, which is not always the rounded exact
 * value.
 */
#define TY_PART_INT 0
#define TY_PART_SCALED 1
#define TY_PART_SUM 2
#define TY_PART_JULIAN 3
typedef struct ty_part_t {
  int kind;
  int scale;
  int64_t num;
  int64_t num2;
  double f;
} ty_part_t;

/*
 * The part of a finite timestamp, date, time or interval. reserved is true if
 * the unit word was reserved (see above). A unit that the type has no part
 * for is TY_ERR_INVALID; a timestamp that is out of range, TY_ERR_RANGE.
 */
int ty_timestamp_part(bool reserved, ty_unit_t code, int64_t ts,
                      ty_part_t *out);

/* The part of broken-down time, as ty_timestamp_part takes it of a timestamp.
 */
int ty_tm_part(ty_unit_t code, const ty_tm_t *tm, int32_t fsec, ty_part_t *out);
int ty_date_part(bool reserved, ty_unit_t code, int32_t date, ty_part_t *out);
int ty_time_part(bool reserved, ty_unit_t code, int64_t t, ty_part_t *out);
int ty_timetz_part(bool reserved, ty_unit_t code, const ty_timetz_t *t,
                   ty_part_t *out);
int ty_interval_part(bool reserved, ty_unit_t code, const ty_interval_t *iv,
                     ty_part_t *out);

/*
 * Make a timestamp fit its precision (0 to 6; -1 or 6 leaves it): rounded to
 * the microsecond digits, away from zero for a half. A precision outside 0 to
 * 6 is TY_ERR_INVALID ("timestamp(%d) precision must be between 0 and 6").
 * An infinite timestamp is not changed.
 */
int ty_timestamp_typmod_error(int32_t typmod); /* cold */
static inline int ty_timestamp_adjust_typmod(int64_t *ts, int32_t typmod) {
  static const int64_t scales[7] = {1000000, 100000, 10000, 1000, 100, 10, 1};
  static const int64_t offsets[7] = {500000, 50000, 5000, 500, 50, 5, 0};

  if (!ty_timestamp_finite(*ts) || typmod == -1 || typmod == 6) {
    return 0;
  }
  if (TY_UNLIKELY(typmod < 0 || typmod > 6)) {
    return ty_timestamp_typmod_error(typmod);
  }
  if (*ts >= 0) {
    *ts = ((*ts + offsets[typmod]) / scales[typmod]) * scales[typmod];
  } else {
    *ts = -((((-*ts) + offsets[typmod]) / scales[typmod]) * scales[typmod]);
  }
  return 0;
}

/* Make a time fit its precision (0 to 6; anything else leaves it). */
static inline void ty_time_adjust_typmod(int64_t *t, int32_t typmod) {
  static const int64_t scales[7] = {1000000, 100000, 10000, 1000, 100, 10, 1};
  static const int64_t offsets[7] = {500000, 50000, 5000, 500, 50, 5, 0};

  if (typmod >= 0 && typmod <= 6) {
    if (*t >= 0) {
      *t = ((*t + offsets[typmod]) / scales[typmod]) * scales[typmod];
    } else {
      *t = -((((-*t) + offsets[typmod]) / scales[typmod]) * scales[typmod]);
    }
  }
}

/*
 * The text of date, time, timestamp and interval, written by the settings
 * the host passes in: a date style, a date order and an interval style
 * (ty_intstyle_t, in ty_interval.h), whose
 * values are PostgreSQL's. The result is written to out, which must have
 * TY_DATETIME_TEXT_MAX bytes, with a NUL; the length is returned. (The
 * special values, infinity, are the host's.) The text read is still in the
 * host.
 */
#define TY_DATETIME_TEXT_MAX 128

typedef enum ty_datestyle_t : int {
  TY_DATES_POSTGRES,
  TY_DATES_ISO,
  TY_DATES_SQL,
  TY_DATES_GERMAN,
  TY_DATES_XSD
} ty_datestyle_t;
typedef enum ty_dateorder_t : int {
  TY_DATEORDER_YMD,
  TY_DATEORDER_DMY,
  TY_DATEORDER_MDY
} ty_dateorder_t;

/* An interval in parts, as PostgreSQL's pg_itm. */
typedef struct ty_itm_t {
  int64_t hour;
  int32_t mday, mon, year, min, sec, usec;
} ty_itm_t;

/* The parts of a finite interval. */
void ty_interval_to_itm(const ty_interval_t *span, ty_itm_t *itm);

/* A date: "2000-01-31" in ISO, and the other styles. */
size_t ty_date_format(const ty_tm_t *tm, ty_datestyle_t style,
                      ty_dateorder_t order, char *out);

/*
 * A time of day, and a timestamp. print_tz writes the zone: tzn is its name
 * (or NULL), tz the offset in seconds west of Greenwich (the sign PostgreSQL
 * uses); isdst below 0 means the zone is not known, and nothing is written.
 */
size_t ty_time_format(const ty_tm_t *tm, int32_t fsec, bool print_tz, int tz,
                      ty_datestyle_t style, char *out);
size_t ty_timestamp_format(const ty_tm_t *tm, int32_t fsec, bool print_tz,
                           int tz, const char *tzn, int isdst,
                           ty_datestyle_t style, ty_dateorder_t order,
                           char *out);

/* An interval, in an interval style. */
size_t ty_interval_format(const ty_itm_t *itm, ty_intstyle_t style, char *out);

/*
 * The text in of date, time and timestamp, as date_in, time_in and
 * timestamp_in read it, up to the typmod (ty_time_adjust_typmod and
 * ty_timestamp_adjust_typmod do that). dateorder is the session's
 * (TY_DATEORDER_*). The words of time zones are the host's: zone gives its
 * hooks, and may be NULL, for a host that has none. Then no abbreviation and
 * no zone name is known. ty_dtzone_default (ty_timezone.h) has ty's zones. The
 * clock is not the host's hook: "now", "today", "tomorrow" and "yesterday" read
 * the thread's transaction time in its session zone (ty_xact_now), and are bad
 * if the thread has none.
 *
 * On an error the result is -1. If the text is bad, the error is
 * TY_ERR_INVALID, and *dterr is PostgreSQL's code for it (TY_DTERR_*), with
 * the zone's name in *extra for a code that has one. If the value is out of
 * range ("date out of range", "timestamp out of range"), the error is
 * TY_ERR_RANGE, and *dterr is 0. The host words both.
 */
#define TY_DTERR_BAD_FORMAT (-1)
#define TY_DTERR_FIELD_OVERFLOW (-2)
#define TY_DTERR_MD_FIELD_OVERFLOW (-3) /* a hint about DateStyle */
#define TY_DTERR_INTERVAL_OVERFLOW (-4)
#define TY_DTERR_TZDISP_OVERFLOW (-5)
#define TY_DTERR_BAD_TIMEZONE (-6)
#define TY_DTERR_BAD_ZONE_ABBREV (-7)

/*
 * A zone written as a number, with its sign: +hh, +hhmm, +hh:mm or
 * +hh:mm:ss, in *tz as the seconds west of UTC. Returns 0, or a TY_DTERR_*
 * code: BAD_FORMAT for a text that is not one, TZDISP_OVERFLOW for a number
 * that is too large.
 */
int ty_zone_offset_parse(const char *str, int *tz);

/*
 * What the zone hook says a word is. The values are PostgreSQL's, so that
 * a host whose lookup gives them need not translate each word.
 */
enum {
  TY_ABBREV_TZ = 5,    /* a fixed offset, standard time */
  TY_ABBREV_DTZ = 6,   /* a fixed offset, daylight time */
  TY_ABBREV_DYNTZ = 7, /* a zone's own: its offset depends on the date */
  TY_ABBREV_NONE = 31  /* not an abbreviation */
};

/*
 * What a code for an error needs for its message. The two strings come
 * first, as in PostgreSQL's DateTimeErrorExtra, so that a host may pass this
 * to its own lookup. timezone is the name of the zone that failed
 * (TY_DTERR_BAD_TIMEZONE and _BAD_ZONE_ABBREV), abbrev the abbreviation that
 * names it (the second). A string is the host's, or in buf.
 */
typedef struct ty_dtin_extra_t {
  const char *timezone;
  const char *abbrev;
  char buf[136];
} ty_dtin_extra_t;

/*
 * The hooks of the host. A member that is NULL means the host has none, as
 * above. ctx is passed back to each.
 *
 * abbrev: Is the lower-case word a time zone abbreviation? Set *type
 *   (TY_ABBREV_*), and *offset and *tz on every return; for TZ and DTZ,
 *   *offset in seconds east of Greenwich, as PostgreSQL's table of
 *   abbreviations has it (PST is -28800); for DYNTZ, *tz to the zone, an
 *   opaque pointer. field is the index of the word in the text, for a cache.
 *   Return 0, or a TY_DTERR_* code, with *extra filled.
 * zone: Is the word the name of a zone ("America/New_York")? The zone, an
 *   opaque pointer, or NULL.
 * zone_fixed: Does the zone have one offset at all times? If so, set
 *   *gmtoff to it in seconds east of Greenwich, and return 1.
 * offset: The offset in seconds west of Greenwich of a zone at a local time
 *   (what PostgreSQL's DetermineTimeZoneOffset gives); tz is the zone from
 *   the hook zone, or NULL for the session's zone. A time of day with no
 *   date has mday 0: the date is then today's, in the session's zone. NULL for
 * a text of a type with no zone (date, time, timestamp), which reads no offset:
 * then none is asked for. abbrev_offset: The same for a dynamic abbreviation
 * (DetermineTimeZoneAbbrev Offset): abbrev is the lower-case word, tz the zone
 * the hook abbrev gave; mday is 0 for no date, as above.
 */
typedef struct ty_dtzone_t {
  void *ctx;
  int (*abbrev)(void *ctx, int field, const char *lowtoken, int *type,
                int *offset, const void **tz, ty_dtin_extra_t *extra);
  const void *(*zone)(void *ctx, const char *name);
  int (*zone_fixed)(void *ctx, const void *tz, long *gmtoff);
  int (*offset)(void *ctx, const ty_tm_t *tm, const void *tz);
  int (*abbrev_offset)(void *ctx, const ty_tm_t *tm, const char *abbrev,
                       const void *tz);
} ty_dtzone_t;

int ty_date_parse(const char *str, ty_dateorder_t dateorder,
                  const ty_dtzone_t *zone, int32_t *out, int *dterr,
                  ty_dtin_extra_t *extra);
int ty_time_parse(const char *str, ty_dateorder_t dateorder,
                  const ty_dtzone_t *zone, int64_t *out, int *dterr,
                  ty_dtin_extra_t *extra);
int ty_timestamp_parse(const char *str, ty_dateorder_t dateorder,
                       const ty_dtzone_t *zone, int64_t *out, int *dterr,
                       ty_dtin_extra_t *extra);

/*
 * The text in of timestamptz and timetz (timestamptz_in and timetz_in), up to
 * the typmod. They read the zone of the text, or else the session's, with
 * the hooks offset and abbrev_offset, so those must be there. A timestamptz
 * is the instant, in UTC. A timetz is the time as written, with its zone in
 * seconds west of Greenwich.
 */
int ty_timestamptz_parse(const char *str, ty_dateorder_t dateorder,
                         const ty_dtzone_t *zone, int64_t *out, int *dterr,
                         ty_dtin_extra_t *extra);
int ty_timetz_parse(const char *str, ty_dateorder_t dateorder,
                    const ty_dtzone_t *zone, ty_timetz_t *out, int *dterr,
                    ty_dtin_extra_t *extra);

#endif
