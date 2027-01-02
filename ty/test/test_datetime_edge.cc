/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * Tests of the dates, times, timestamps and intervals at the edges of their
 * ranges and of the calendar. Each row is an operation, the text of its
 * arguments, and PostgreSQL 18.6's answer: the text of the result, or "E" and
 * the SQLSTATE of the error. dg/test/select_datetime_edge.sql has the same rows
 * in SQL.
 */
#include <stdlib.h>

#include <string>

#include "doctest.h"
#include "ty_datetime.h"
#include "ty_datetime_text.h"
#include "ty_float.h"
#include "ty_interval.h"
#include "ty_timezone.h"

namespace {

struct edge_t {
  const char *op;
  const char *a;
  const char *b;
  const char *c;
  const char *want;
};

/* The error of the last call, as the SQLSTATE digres gives it. invalid is the
 * one of TY_ERR_INVALID, which depends on the operation. */
std::string error_of(const char *invalid = "22008") {
  switch (ty_errnum()) {
  case TY_ERR_DIVZERO:
    return "E 22012";
  case TY_ERR_INVALID:
    return std::string("E ") + invalid;
  default:
    return "E 22008";
  }
}

/* The error of a text that does not parse, as its SQLSTATE. */
std::string parse_error(int dterr) {
  switch (dterr) {
  case TY_DTERR_BAD_FORMAT:
    return "E 22007";
  case TY_DTERR_INTERVAL_OVERFLOW:
    return "E 22015";
  case TY_DTERR_TZDISP_OVERFLOW:
    return "E 22009";
  default: /* a field, or the whole, is out of range */
    return "E 22008";
  }
}

/* Read a timestamp that is right. */
int64_t ts_of(const char *s) {
  int64_t t = 0;
  int dterr;
  ty_dtin_extra_t x;

  INFO(s);
  REQUIRE(0 ==
          ty_timestamp_parse(s, TY_DATEORDER_MDY, nullptr, &t, &dterr, &x));
  return t;
}

/* Read a date that is right. */
int32_t date_of(const char *s) {
  int32_t d = 0;
  int dterr;
  ty_dtin_extra_t x;

  INFO(s);
  REQUIRE(0 == ty_date_parse(s, TY_DATEORDER_MDY, nullptr, &d, &dterr, &x));
  return d;
}

/* Read a time that is right. */
int64_t time_of(const char *s) {
  int64_t t = 0;
  int dterr;
  ty_dtin_extra_t x;

  INFO(s);
  REQUIRE(0 == ty_time_parse(s, TY_DATEORDER_MDY, nullptr, &t, &dterr, &x));
  return t;
}

/* Read an interval that is right. */
ty_interval_t iv_of(const char *s) {
  ty_interval_t iv = {0, 0, 0};
  int dterr;

  INFO(s);
  REQUIRE(0 == ty_interval_parse(s, TY_INTERVAL_FULL_RANGE,
                                 TY_INTSTYLE_POSTGRES, &iv, &dterr));
  return iv;
}

/* The text of a timestamp, in the ISO style. */
std::string text_of_ts(int64_t t) {
  ty_tm_t tm;
  int32_t fsec;
  char out[TY_DATETIME_TEXT_MAX];

  if (!ty_timestamp_finite(t)) {
    return t < 0 ? "-infinity" : "infinity";
  }
  REQUIRE(0 == ty_timestamp_to_tm(t, &tm, &fsec));
  ty_timestamp_format(&tm, fsec, 0, 0, nullptr, -1, TY_DATES_ISO,
                      TY_DATEORDER_MDY, out);
  return out;
}

/* The text of a date, in the ISO style. */
std::string text_of_date(int32_t d) {
  ty_tm_t tm = {0, 0, 0, 0, 0, 0};
  char out[TY_DATETIME_TEXT_MAX];

  if (!ty_date_finite(d)) {
    return d < 0 ? "-infinity" : "infinity";
  }
  ty_j2date(d + 2451545, &tm.year, &tm.mon, &tm.mday);
  ty_date_format(&tm, TY_DATES_ISO, TY_DATEORDER_MDY, out);
  return out;
}

/* The text of a time, with its zone if it has one. */
std::string text_of_time(int64_t t, int has_zone = 0, int zone = 0) {
  ty_tm_t tm = {0, 0, 0, 0, 0, 0};
  char out[TY_DATETIME_TEXT_MAX];

  tm.hour = (int)(t / 3600000000);
  tm.min = (int)(t / 60000000 % 60);
  tm.sec = (int)(t / 1000000 % 60);
  ty_time_format(&tm, (int32_t)(t % 1000000), has_zone, zone, TY_DATES_ISO,
                 out);
  return out;
}

/* The text of an interval, in the postgres style. */
std::string text_of_iv(const ty_interval_t &iv) {
  ty_itm_t itm;
  char out[TY_DATETIME_TEXT_MAX];

  if (ty_interval_not_finite(&iv)) {
    return ty_interval_is_noend(&iv) ? "infinity" : "-infinity";
  }
  ty_interval_to_itm(&iv, &itm);
  ty_interval_format(&itm, TY_INTSTYLE_POSTGRES, out);
  return out;
}

/* Read the text e.a as the type e.op names, and write it again. */
std::string run_text(const edge_t &e) {
  std::string op = e.op;
  int dterr = 0;
  ty_dtin_extra_t x;

  if (op == "interval") {
    ty_interval_t iv = {0, 0, 0};

    return 0 == ty_interval_parse(e.a, TY_INTERVAL_FULL_RANGE,
                                  TY_INTSTYLE_POSTGRES, &iv, &dterr)
               ? text_of_iv(iv)
               : parse_error(dterr);
  }
  if (op == "date") {
    int32_t d;

    return 0 == ty_date_parse(e.a, TY_DATEORDER_MDY, nullptr, &d, &dterr, &x)
               ? text_of_date(d)
               : parse_error(dterr);
  }
  if (op == "timetz") {
    ty_timetz_t t;

    return 0 == ty_timetz_parse(e.a, TY_DATEORDER_MDY, nullptr, &t, &dterr, &x)
               ? text_of_time(t.time, 1, t.zone)
               : parse_error(dterr);
  }
  int64_t t;

  if (op == "time") {
    return 0 == ty_time_parse(e.a, TY_DATEORDER_MDY, nullptr, &t, &dterr, &x)
               ? text_of_time(t)
               : parse_error(dterr);
  }
  REQUIRE(op == "timestamp");
  return 0 == ty_timestamp_parse(e.a, TY_DATEORDER_MDY, nullptr, &t, &dterr, &x)
             ? text_of_ts(t)
             : parse_error(dterr);
}

/* An operation of intervals. */
std::string run_interval(const edge_t &e) {
  std::string op = e.op;
  ty_interval_t a = iv_of(e.a), r = a;
  int rc;

  if (op == "iv+iv" || op == "iv-iv" || op == "iv<=>iv") {
    ty_interval_t b = iv_of(e.b);

    if (op == "iv<=>iv") {
      return std::to_string(ty_interval_cmp(&a, &b));
    }
    rc = op == "iv+iv" ? ty_interval_add(&a, &b, &r)
                       : ty_interval_sub(&a, &b, &r);
  } else if (op == "-iv") {
    rc = ty_interval_neg(&a, &r);
  } else if (op == "iv*f") {
    rc = ty_interval_mul(&a, strtod(e.b, nullptr), &r);
  } else if (op == "iv/f") {
    rc = ty_interval_div(&a, strtod(e.b, nullptr), &r);
  } else if (op == "justify_hours") {
    rc = ty_interval_justify_hours(&a, &r);
  } else if (op == "justify_days") {
    rc = ty_interval_justify_days(&a, &r);
  } else if (op == "justify_interval") {
    rc = ty_interval_justify(&a, &r);
  } else {
    REQUIRE(op == "iv(p)");
    rc = ty_interval_adjust_typmod(
        &r, TY_INTERVAL_TYPMOD(atoi(e.b), TY_INTERVAL_FULL_RANGE));
  }
  return 0 == rc ? text_of_iv(r) : error_of();
}

/* An operation of dates, times and timestamps that needs no zone. */
std::string run_move(const edge_t &e) {
  std::string op = e.op;
  int64_t r;
  int32_t d;
  ty_interval_t iv;

  if (op == "ts+iv" || op == "ts-iv") {
    iv = iv_of(e.b);
    return 0 == (op == "ts+iv" ? ty_timestamp_add_interval(ts_of(e.a), &iv, &r)
                               : ty_timestamp_sub_interval(ts_of(e.a), &iv, &r))
               ? text_of_ts(r)
               : error_of();
  }
  if (op == "ts-ts" || op == "age") {
    return 0 == (op == "age" ? ty_timestamp_age(ts_of(e.a), ts_of(e.b), &iv)
                             : ty_timestamp_diff(ts_of(e.a), ts_of(e.b), &iv))
               ? text_of_iv(iv)
               : error_of();
  }
  if (op == "date+int") {
    return 0 == ty_date_add_days(date_of(e.a), (int32_t)atoll(e.b), &d)
               ? text_of_date(d)
               : error_of();
  }
  if (op == "date-date") {
    return 0 == ty_date_diff(date_of(e.a), date_of(e.b), &d) ? std::to_string(d)
                                                             : error_of();
  }
  if (op == "date->ts") {
    return 0 == ty_date_to_timestamp(date_of(e.a), &r, nullptr) ? text_of_ts(r)
                                                                : error_of();
  }
  if (op == "ts->date") {
    return 0 == ty_timestamp_to_date(ts_of(e.a), &d) ? text_of_date(d)
                                                     : error_of();
  }
  if (op == "ts(p)") {
    r = ts_of(e.a);
    return 0 == ty_timestamp_adjust_typmod(&r, atoi(e.b)) ? text_of_ts(r)
                                                          : error_of();
  }
  if (op == "time+iv" || op == "time-iv") {
    iv = iv_of(e.b);
    return 0 == (op == "time+iv" ? ty_time_add_interval(time_of(e.a), &iv, &r)
                                 : ty_time_sub_interval(time_of(e.a), &iv, &r))
               ? text_of_time(r)
               : error_of();
  }
  if (op == "iv->time") {
    iv = iv_of(e.a);
    return 0 == ty_interval_to_time(&iv, &r) ? text_of_time(r) : error_of();
  }
  if (op == "time(p)") {
    r = time_of(e.a);
    ty_time_adjust_typmod(&r, atoi(e.b));
    return text_of_time(r);
  }
  if (op == "make_date") {
    return 0 == ty_date_make((int32_t)atoll(e.a), atoi(e.b), atoi(e.c), &d)
               ? text_of_date(d)
               : error_of();
  }
  if (op == "make_time") {
    return 0 == ty_time_make(atoi(e.a), atoi(e.b), strtod(e.c, nullptr), &r)
               ? text_of_time(r)
               : error_of();
  }
  REQUIRE(op == "epoch");
  return 0 == ty_timestamptz_from_epoch(strtod(e.a, nullptr), &r)
             ? text_of_ts(r)
             : error_of();
}

/* The float8 of a part, in its shortest text. */
std::string text_of_part(const ty_part_t &p) {
  char out[64];

  return std::string(out, ty_fp64_format(p.f, 1, out));
}

/* date_trunc, date_part and date_bin. */
std::string run_unit(const edge_t &e) {
  std::string op = e.op;
  int64_t r;
  int kind;
  ty_unit_t code;
  ty_interval_t iv;
  ty_part_t p;

  if (op == "bin") {
    iv = iv_of(e.a);
    return 0 == ty_timestamp_bin(&iv, ts_of(e.b), ts_of(e.c), &r)
               ? text_of_ts(r)
               : error_of("0A000");
  }
  if (op == "trunc" || op == "trunc iv") {
    if (!ty_datetime_unit(e.a, &code)) {
      return "E 22023";
    }
    if (op == "trunc") {
      return 0 == ty_timestamp_trunc(code, ts_of(e.b), &r) ? text_of_ts(r)
                                                           : error_of("0A000");
    }
    iv = iv_of(e.b);
    return 0 == ty_interval_trunc(code, &iv, &iv) ? text_of_iv(iv)
                                                  : error_of("0A000");
  }
  kind = ty_datetime_part_unit(e.a, op == "part iv", &code);
  if (0 == kind) {
    return "E 22023";
  }
  if (op == "part iv") {
    iv = iv_of(e.b);
    return 0 == ty_interval_part(2 == kind, code, &iv, &p) ? text_of_part(p)
                                                           : error_of("0A000");
  }
  REQUIRE(op == "part");
  return 0 == ty_timestamp_part(2 == kind, code, ts_of(e.b), &p)
             ? text_of_part(p)
             : error_of("0A000");
}

/* An operation of timestamptz in the zone of New York. */
std::string run_zone(const edge_t &e) {
  const ty_tz_t *ny = ty_tz_find("America/New_York");
  std::string op = e.op;
  int64_t r;
  int kind;
  ty_unit_t code;
  ty_interval_t iv;
  ty_part_t p;

  REQUIRE(nullptr != ny);
  if (op == "local->utc") {
    return 0 == ty_timestamp_to_timestamptz(ny, ts_of(e.a), &r, nullptr)
               ? text_of_ts(r)
               : error_of();
  }
  if (op == "utc->local") {
    return 0 == ty_timestamptz_to_timestamp(ny, ts_of(e.a), &r) ? text_of_ts(r)
                                                                : error_of();
  }
  if (op == "tz+iv" || op == "tz-iv") {
    iv = iv_of(e.b);
    return 0 == (op == "tz+iv"
                     ? ty_timestamptz_add_interval(ny, ts_of(e.a), &iv, &r)
                     : ty_timestamptz_sub_interval(ny, ts_of(e.a), &iv, &r))
               ? text_of_ts(r)
               : error_of();
  }
  if (op == "tz trunc") {
    REQUIRE(0 != ty_datetime_unit(e.a, &code));
    return 0 == ty_timestamptz_trunc(ny, code, ts_of(e.b), &r) ? text_of_ts(r)
                                                               : error_of();
  }
  if (op == "tz part") {
    kind = ty_datetime_part_unit(e.a, 0, &code);
    REQUIRE(0 != kind);
    return 0 == ty_timestamptz_part(ny, 2 == kind, code, ts_of(e.b), &p)
               ? text_of_part(p)
               : error_of();
  }
  REQUIRE(op == "tz age");
  return 0 == ty_timestamptz_age(ny, ts_of(e.a), ts_of(e.b), &iv)
             ? text_of_iv(iv)
             : error_of();
}

/* in_range(a, b, c, sub = false, less = true) of times. */
std::string run_range(const edge_t &e) {
  ty_interval_t offset = iv_of(e.c);
  int r;

  REQUIRE(std::string("time in_range") == e.op);
  return 0 == ty_time_in_range(time_of(e.a), time_of(e.b), &offset, 0, 1, &r)
             ? (r ? "true" : "false")
             : error_of("22013");
}

/* Check that each row gives PostgreSQL's answer. */
template <size_t N>
void check(const edge_t (&rows)[N], std::string (*run)(const edge_t &)) {
  for (const edge_t &e : rows) {
    std::string row =
        std::string(e.op) + " | " + e.a + " | " + e.b + " | " + e.c;

    INFO(row);
    CHECK(run(e) == std::string(e.want));
  }
}

} // namespace

// Verify the text of a date or a time at the edges. Reading text, at the two
// ends of each range, in leap years, at the end of a day and at the widest
// zone.
// 1. Dates.
// 2. Timestamps: a field that carries, and one that is refused.
// 3. Times: the day ends at 24:00:00.
// 4. Times with a zone: an offset is less than 16 hours.
TEST_CASE("the text of a date or a time at the edges") {
  static const edge_t rows[] = {
      // 1. Dates.
      {"date", "4714-11-24 BC", "", "", "4714-11-24 BC"},
      {"date", "4714-11-23 BC", "", "", "E 22008"},
      {"date", "5874897-12-31", "", "", "5874897-12-31"},
      {"date", "5874898-01-01", "", "", "E 22008"},
      {"date", "0000-01-01", "", "", "E 22008"},
      {"date", "0001-12-31 BC", "", "", "0001-12-31 BC"},
      {"date", "0001-02-29 BC", "", "", "0001-02-29 BC"},
      {"date", "0005-02-29 BC", "", "", "0005-02-29 BC"},
      {"date", "0004-02-29 BC", "", "", "E 22008"},
      {"date", "1900-02-29", "", "", "E 22008"},
      {"date", "2000-02-29", "", "", "2000-02-29"},
      {"date", "2023-02-29", "", "", "E 22008"},
      {"date", "2024-02-30", "", "", "E 22008"},
      {"date", "2024-04-31", "", "", "E 22008"},
      {"date", "69-01-01", "", "", "E 22008"},
      {"date", "70-01-01", "", "", "E 22008"},
      {"date", "J0", "", "", "4714-11-24 BC"},
      {"date", "J2147483647", "", "", "E 22008"},
      {"date", "J2147483648", "", "", "E 22008"},
      {"date", "J2147483494", "", "", "E 22008"},
      {"date", "2024.366", "", "", "2024-12-31"},
      {"date", "2023.366", "", "", "2024-01-01"},
      {"date", "2024.000", "", "", "E 22007"},
      {"date", "2024.367", "", "", "E 22007"},
      {"date", "5874897.365", "", "", "5874897-12-31"},
      {"date", "5874898.153", "", "", "E 22008"},
      {"date", "5874898.154", "", "", "E 22008"},
      {"date", "5874898.366", "", "", "E 22008"},
      {"date", "infinity", "", "", "infinity"},
      {"date", "-infinity", "", "", "-infinity"},
      {"date", "", "", "", "E 22007"},
      // 2. Timestamps: a field that carries, and one that is refused.
      {"timestamp", "4714-11-24 00:00:00 BC", "", "", "4714-11-24 00:00:00 BC"},
      {"timestamp", "4714-11-23 23:59:59.999999 BC", "", "", "E 22008"},
      {"timestamp", "4714-11-23 23:59:59.9999999 BC", "", "",
       "4714-11-24 00:00:00 BC"},
      {"timestamp", "294276-12-31 23:59:59.999999", "", "",
       "294276-12-31 23:59:59.999999"},
      {"timestamp", "294276-12-31 23:59:59.9999999", "", "", "E 22008"},
      {"timestamp", "294277-01-01 00:00:00", "", "", "E 22008"},
      {"timestamp", "294276.366", "", "", "294276-12-31 00:00:00"},
      {"timestamp", "294277.001", "", "", "E 22008"},
      {"timestamp", "5874898.265", "", "", "E 22008"},
      {"timestamp", "2024-12-31 24:00:00", "", "", "2025-01-01 00:00:00"},
      {"timestamp", "2024-12-31 24:00:01", "", "", "E 22008"},
      {"timestamp", "2024-12-31 23:59:60", "", "", "2025-01-01 00:00:00"},
      {"timestamp", "2024-12-31 23:59:60.5", "", "", "E 22008"},
      {"timestamp", "2024-12-31 23:59:61", "", "", "E 22008"},
      {"timestamp", "2024-02-28 23:59:59.9999995", "", "",
       "2024-02-29 00:00:00"},
      {"timestamp", "2024-01-01 12:00 am", "", "", "2024-01-01 00:00:00"},
      {"timestamp", "2024-01-01 12:00 pm", "", "", "2024-01-01 12:00:00"},
      {"timestamp", "2024-01-01 13:00 pm", "", "", "E 22008"},
      {"timestamp", "2024-01-01 0:30 am", "", "", "2024-01-01 00:30:00"},
      {"timestamp", "20240229T235959", "", "", "2024-02-29 23:59:59"},
      {"timestamp", "2024-01-01 25:00", "", "", "E 22008"},
      {"timestamp", "epoch", "", "", "1970-01-01 00:00:00"},
      {"timestamp", "infinity", "", "", "infinity"},
      // 3. Times: the day ends at 24:00:00.
      {"time", "24:00:00", "", "", "24:00:00"},
      {"time", "24:00:00.000001", "", "", "E 22008"},
      {"time", "23:59:59.9999999", "", "", "24:00:00"},
      {"time", "23:59:60", "", "", "24:00:00"},
      {"time", "23:59:60.5", "", "", "E 22008"},
      {"time", "00:00:60", "", "", "00:01:00"},
      {"time", "12:00 am", "", "", "00:00:00"},
      {"time", "12:59:59.5 am", "", "", "00:59:59.5"},
      {"time", "allballs", "", "", "00:00:00"},
      {"time", "-00:01", "", "", "E 22007"},
      {"time", "1:2:3", "", "", "01:02:03"},
      {"time", "0102", "", "", "01:02:00"},
      // 4. Times with a zone: an offset is less than 16 hours.
      {"timetz", "00:00+15:59:59", "", "", "00:00:00+15:59:59"},
      {"timetz", "00:00-15:59:59", "", "", "00:00:00-15:59:59"},
      {"timetz", "00:00+16", "", "", "E 22009"},
      {"timetz", "00:00-16", "", "", "E 22009"},
      {"timetz", "24:00:00+00", "", "", "24:00:00+00"},
      {"timetz", "23:59:60-08", "", "", "24:00:00-08"},
      {"timetz", "01:02:03.000001+05:30", "", "", "01:02:03.000001+05:30"},
  };

  check(rows, run_text);
}

// Verify the text of an interval at the edges. Reading the text of an
// interval where a part is at the end of its type, a fraction is carried, or
// a sign is shared.
// 1. The units and their fractions.
// 2. The ISO 8601 forms.
TEST_CASE("the text of an interval at the edges") {
  static const edge_t rows[] = {
      // 1. The units and their fractions.
      {"interval", "2147483647 mons", "", "", "178956970 years 7 mons"},
      {"interval", "2147483648 mons", "", "", "E 22015"},
      {"interval", "-2147483648 mons", "", "", "-178956970 years -8 mons"},
      {"interval", "-2147483649 mons", "", "", "E 22015"},
      {"interval", "178956970 years 7 mons", "", "", "178956970 years 7 mons"},
      {"interval", "178956970 years 8 mons", "", "", "E 22008"},
      {"interval", "178956971 years", "", "", "E 22008"},
      {"interval", "-178956970 years -8 mons", "", "",
       "-178956970 years -8 mons"},
      {"interval", "2147483647 days", "", "", "2147483647 days"},
      {"interval", "2147483648 days", "", "", "E 22015"},
      {"interval", "-2147483648 days", "", "", "-2147483648 days"},
      {"interval", "306783378 weeks 1 day", "", "", "2147483647 days"},
      {"interval", "306783378 weeks 2 days", "", "", "E 22015"},
      {"interval", "9223372036854775807 microseconds", "", "",
       "2562047788:00:54.775807"},
      {"interval", "9223372036854775808 microseconds", "", "", "E 22015"},
      {"interval", "-9223372036854775808 microseconds", "", "",
       "-2562047788:00:54.775808"},
      {"interval", "-9223372036854775809 microseconds", "", "", "E 22015"},
      {"interval", "2562047788:00:54.775807", "", "",
       "2562047788:00:54.775807"},
      {"interval", "2562047788:00:54.775808", "", "", "E 22015"},
      {"interval", "-2562047788:00:54.775808", "", "", "E 22007"},
      {"interval", "-2562047788:00:54.775809", "", "", "E 22007"},
      {"interval", "2147483647 mons 2147483647 days 9223372036854775807 usecs",
       "", "", "infinity"},
      {"interval",
       "-2147483648 mons -2147483648 days -9223372036854775808 usecs", "", "",
       "-infinity"},
      {"interval", "infinity", "", "", "infinity"},
      {"interval", "-infinity", "", "", "-infinity"},
      {"interval", "infinity ago", "", "", "E 22007"},
      {"interval", "-2147483648 mons ago", "", "", "E 22015"},
      {"interval", "-9223372036854775808 usecs ago", "", "", "E 22015"},
      {"interval", "1.5 years", "", "", "1 year 6 mons"},
      {"interval", "1.99999 years", "", "", "2 years"},
      {"interval", "0.5 mons", "", "", "15 days"},
      {"interval", "-0.5 mons", "", "", "-15 days"},
      {"interval", "1.5 mons", "", "", "1 mon 15 days"},
      {"interval", "0.5 weeks", "", "", "3 days 12:00:00"},
      {"interval", "1.5 days", "", "", "1 day 12:00:00"},
      {"interval", "0.1 days", "", "", "02:24:00"},
      {"interval", "-1.5 days ago", "", "", "1 day 12:00:00"},
      {"interval", "1 day -00:00:01", "", "", "1 day -00:00:01"},
      {"interval", "-1 day 00:00:01", "", "", "-1 days +00:00:01"},
      {"interval", "-1 12:00:00", "", "", "-1 days +12:00:00"},
      {"interval", "1-2", "", "", "1 year 2 mons"},
      {"interval", "-1-2", "", "", "-1 years -2 mons"},
      {"interval", "1-12", "", "", "E 22015"},
      {"interval", "1 2", "", "", "E 22007"},
      {"interval", "1e3 secs", "", "", "E 22007"},
      {"interval", ".5 secs", "", "", "00:00:00.5"},
      {"interval", "-.5 secs", "", "", "E 22007"},
      {"interval", "0.0000005 secs", "", "", "00:00:00"},
      {"interval", "0.0000015 secs", "", "", "00:00:00.000001"},
      {"interval", "100:59:60", "", "", "101:00:00"},
      {"interval", "00:60:00", "", "", "E 22015"},
      {"interval", "1:2:3.9999995", "", "", "01:02:04"},
      {"interval", "1 day 1 day", "", "", "E 22007"},
      {"interval", "", "", "", "E 22007"},
      {"interval", "1", "", "", "00:00:01"},
      {"interval", "1 dayz", "", "", "E 22007"},
      {"interval", "1 century 1 decade", "", "", "110 years"},
      {"interval", "0.1 millennium", "", "", "100 years"},
      // 2. The ISO 8601 forms.
      {"interval", "P", "", "", "E 22007"},
      {"interval", "PT", "", "", "00:00:00"},
      {"interval", "P0D", "", "", "00:00:00"},
      {"interval", "P1Y2M3DT4H5M6.789S", "", "",
       "1 year 2 mons 3 days 04:05:06.789"},
      {"interval", "P-1Y-2M", "", "", "-1 years -2 mons"},
      {"interval", "-P1D", "", "", "E 22007"},
      {"interval", "P1.5Y", "", "", "1 year 6 mons"},
      {"interval", "P0.5M", "", "", "15 days"},
      {"interval", "P1W", "", "", "7 days"},
      {"interval", "P1W1D", "", "", "8 days"},
      {"interval", "PT2562047788H54.775807S", "", "",
       "2562047788:00:54.775807"},
      {"interval", "PT2562047789H", "", "", "E 22015"},
      {"interval", "P2147483647D", "", "", "2147483647 days"},
      {"interval", "P2147483648D", "", "", "E 22015"},
      {"interval", "P0001-02-03T04:05:06", "", "",
       "1 year 2 mons 3 days 04:05:06"},
      {"interval", "P00010203T040506", "", "", "1 year 2 mons 3 days 04:05:06"},
      {"interval", "PT-0.000001S", "", "", "-00:00:00.000001"},
      {"interval", "P1Y1Y", "", "", "2 years"},
      {"interval", "PT1S2", "", "", "E 22007"},
  };

  check(rows, run_text);
}

// Verify the arithmetic of intervals at the edges. Each part at the end of
// its type, a fraction that is carried down, a zero that divides, and the
// infinities.
// 1. Sums and differences.
// 2. Signs.
// 3. Products and quotients with a float8.
// 4. The order: a month is 30 days, and a day is 24 hours.
// 5. justify_hours, justify_days and justify_interval.
// 6. The precision.
TEST_CASE("the arithmetic of intervals at the edges") {
  static const edge_t rows[] = {
      // 1. Sums and differences.
      {"iv+iv", "2147483647 mons", "1 mon", "", "E 22008"},
      {"iv+iv", "-2147483648 mons", "-1 mon", "", "E 22008"},
      {"iv+iv", "2147483647 days", "1 day", "", "E 22008"},
      {"iv+iv", "9223372036854775807 usecs", "1 usec", "", "E 22008"},
      {"iv+iv", "2147483647 days", "24:00:00", "", "2147483647 days 24:00:00"},
      {"iv+iv", "infinity", "-infinity", "", "E 22008"},
      {"iv+iv", "infinity", "infinity", "", "infinity"},
      {"iv+iv", "-infinity", "1 day", "", "-infinity"},
      {"iv+iv", "2147483647 mons 2147483647 days", "9223372036854775806 usecs",
       "", "178956970 years 7 mons 2147483647 days 2562047788:00:54.775806"},
      {"iv+iv", "2147483647 mons 2147483647 days", "9223372036854775807 usecs",
       "", "E 22008"},
      {"iv-iv", "0", "-2147483648 mons", "", "E 22008"},
      {"iv-iv", "-1 mon", "-2147483648 mons", "", "178956970 years 7 mons"},
      {"iv-iv", "-2147483648 days", "1 day", "", "E 22008"},
      {"iv-iv", "infinity", "infinity", "", "E 22008"},
      {"iv-iv", "infinity", "-infinity", "", "infinity"},
      {"iv-iv", "1 day", "infinity", "", "-infinity"},
      {"iv-iv", "0", "-9223372036854775808 usecs", "", "E 22008"},
      // 2. Signs.
      {"-iv", "-2147483648 mons", "", "", "E 22008"},
      {"-iv", "2147483647 mons", "", "", "-178956970 years -7 mons"},
      {"-iv", "-2147483648 days", "", "", "E 22008"},
      {"-iv", "-9223372036854775808 usecs", "", "", "E 22008"},
      {"-iv", "infinity", "", "", "-infinity"},
      {"-iv", "1 mon -1 day 00:00:01", "", "", "-1 mons +1 day -00:00:01"},
      // 3. Products and quotients with a float8.
      {"iv*f", "1 mon", "0.5", "", "15 days"},
      {"iv*f", "1 mon", "1.5", "", "1 mon 15 days"},
      {"iv*f", "1 mon", "-0.5", "", "-15 days"},
      {"iv*f", "1 day", "0.5", "", "12:00:00"},
      {"iv*f", "1 day", "-0.1", "", "-02:24:00"},
      {"iv*f", "1 year 1 mon 1 day 01:01:01", "0.25", "",
       "3 mons 7 days 18:15:15.25"},
      {"iv*f", "2147483647 mons", "1", "", "178956970 years 7 mons"},
      {"iv*f", "2147483647 mons", "2", "", "E 22008"},
      {"iv*f", "-2147483648 mons", "1", "", "-178956970 years -8 mons"},
      {"iv*f", "-2147483648 mons", "-1", "", "E 22008"},
      {"iv*f", "2147483647 days", "1.0000000005", "", "E 22008"},
      {"iv*f", "9223372036854775807 usecs", "1", "", "E 22008"},
      {"iv*f", "9223372036854775807 usecs", "-1", "",
       "-2562047788:00:54.775808"},
      {"iv*f", "1 usec", "0.5", "", "00:00:00"},
      {"iv*f", "1 usec", "1.5", "", "00:00:00.000002"},
      {"iv*f", "3 usecs", "0.5", "", "00:00:00.000002"},
      {"iv*f", "1 mon", "NaN", "", "E 22008"},
      {"iv*f", "1 mon", "Infinity", "", "infinity"},
      {"iv*f", "-1 mon", "Infinity", "", "-infinity"},
      {"iv*f", "0", "Infinity", "", "E 22008"},
      {"iv*f", "infinity", "0", "", "E 22008"},
      {"iv*f", "infinity", "-2", "", "-infinity"},
      {"iv*f", "1 mon -30 days", "Infinity", "", "E 22008"},
      {"iv*f", "1 mon", "0", "", "00:00:00"},
      {"iv*f", "30 days", "1e300", "", "E 22008"},
      {"iv/f", "1 mon", "2", "", "15 days"},
      {"iv/f", "1 mon", "3", "", "10 days"},
      {"iv/f", "1 year", "7", "", "1 mon 21 days 10:17:08.5344"},
      {"iv/f", "1 day", "7", "", "03:25:42.857143"},
      {"iv/f", "1 day", "0", "", "E 22012"},
      {"iv/f", "1 day", "-0", "", "E 22012"},
      {"iv/f", "infinity", "0", "", "E 22012"},
      {"iv/f", "infinity", "-1", "", "-infinity"},
      {"iv/f", "infinity", "Infinity", "", "E 22008"},
      {"iv/f", "1 day", "Infinity", "", "00:00:00"},
      {"iv/f", "1 day", "NaN", "", "E 22008"},
      {"iv/f", "2147483647 mons", "0.5", "", "E 22008"},
      {"iv/f", "-2147483648 mons", "-1", "", "E 22008"},
      // 4. The order: a month is 30 days, and a day is 24 hours.
      {"iv<=>iv", "1 mon", "30 days", "", "0"},
      {"iv<=>iv", "1 mon", "720:00:00", "", "0"},
      {"iv<=>iv", "1 mon", "29 days 23:59:59.999999", "", "1"},
      {"iv<=>iv", "1 year", "360 days", "", "0"},
      {"iv<=>iv", "1 year", "365 days", "", "-1"},
      {"iv<=>iv", "infinity",
       "2147483647 mons 2147483647 days 9223372036854775806 usecs", "", "1"},
      {"iv<=>iv", "-infinity",
       "-2147483648 mons -2147483648 days -9223372036854775807 usecs", "",
       "-1"},
      {"iv<=>iv", "infinity", "infinity", "", "0"},
      {"iv<=>iv", "-1 day", "-24:00:00", "", "0"},
      {"iv<=>iv", "2147483647 mons", "-2147483648 mons", "", "1"},
      // 5. justify_hours, justify_days and justify_interval.
      {"justify_hours", "24:00:00", "", "", "1 day"},
      {"justify_hours", "-24:00:00", "", "", "-1 days"},
      {"justify_hours", "1 day -00:00:01", "", "", "23:59:59"},
      {"justify_hours", "-1 day 00:00:01", "", "", "-23:59:59"},
      {"justify_hours", "23:59:59.999999", "", "", "23:59:59.999999"},
      {"justify_hours", "2147483647 days 24:00:00", "", "", "E 22008"},
      {"justify_hours", "2147483647 days 23:59:59", "", "",
       "2147483647 days 23:59:59"},
      {"justify_hours", "-2147483648 days -24:00:00", "", "", "E 22008"},
      {"justify_hours", "infinity", "", "", "infinity"},
      {"justify_days", "30 days", "", "", "1 mon"},
      {"justify_days", "29 days", "", "", "29 days"},
      {"justify_days", "-30 days", "", "", "-1 mons"},
      {"justify_days", "1 mon -1 day", "", "", "29 days"},
      {"justify_days", "-1 mon 1 day", "", "", "-29 days"},
      {"justify_days", "2147483647 mons 30 days", "", "", "E 22008"},
      {"justify_days", "-2147483648 mons -30 days", "", "", "E 22008"},
      {"justify_days", "2147483647 days", "", "",
       "5965232 years 4 mons 7 days"},
      {"justify_interval", "1 mon -1 usec", "", "", "29 days 23:59:59.999999"},
      {"justify_interval", "-1 mon 1 usec", "", "",
       "-29 days -23:59:59.999999"},
      {"justify_interval", "29 days 24:00:00", "", "", "1 mon"},
      {"justify_interval", "1 mon -30 days 1 usec", "", "", "00:00:00.000001"},
      {"justify_interval", "2147483647 mons 29 days 24:00:00", "", "",
       "E 22008"},
      {"justify_interval", "2147483647 days 24:00:00", "", "",
       "5965232 years 4 mons 8 days"},
      {"justify_interval", "-2147483648 mons -30 days", "", "", "E 22008"},
      {"justify_interval", "infinity", "", "", "infinity"},
      // 6. The precision.
      {"iv(p)", "0.5 secs", "0", "", "00:00:01"},
      {"iv(p)", "1.5 secs", "0", "", "00:00:02"},
      {"iv(p)", "-0.5 secs", "0", "", "-00:00:01"},
      {"iv(p)", "0.9999995 secs", "6", "", "00:00:00.999999"},
      {"iv(p)", "23:59:59.9999", "3", "", "24:00:00"},
      {"iv(p)", "-00:00:00.0005", "3", "", "-00:00:00.001"},
      {"iv(p)", "9223372036854775807 usecs", "5", "", "E 22008"},
      {"iv(p)", "infinity", "0", "", "infinity"},
  };

  check(rows, run_interval);
}

// Verify timestamps and dates move at the edges. The ends of the range, the
// ends of the months, the change of the era, and the infinities.
// 1. A timestamp and an interval: a month stops at the end of the month.
// 2. Differences of timestamps, and age.
// 3. Dates, and their casts.
// 4. The precision of a timestamp: it may pass the end, as PostgreSQL's does.
// 5. Times: they wrap at the end of the day.
// 6. Dates, times and instants from numbers.
TEST_CASE("timestamps and dates move at the edges") {
  static const edge_t rows[] = {
      // 1. A timestamp and an interval: a month stops at the end of the
      //    month.
      {"ts+iv", "294276-12-31 23:59:59.999999", "1 usec", "", "E 22008"},
      {"ts+iv", "294276-12-31 23:59:59.999999", "0", "",
       "294276-12-31 23:59:59.999999"},
      {"ts+iv", "4714-11-24 00:00:00 BC", "-1 usec", "", "E 22008"},
      {"ts+iv", "4714-11-25 00:00:00 BC", "-1 day", "",
       "4714-11-24 00:00:00 BC"},
      {"ts+iv", "4714-11-24 00:00:00 BC", "-1 day", "", "E 22008"},
      {"ts+iv", "294276-11-30 12:00:00", "1 mon", "", "294276-12-30 12:00:00"},
      {"ts+iv", "294276-12-01 00:00:00", "1 mon", "", "E 22008"},
      {"ts+iv", "4714-12-24 00:00:00 BC", "-1 mon", "",
       "4714-11-24 00:00:00 BC"},
      {"ts+iv", "4714-12-23 00:00:00 BC", "-1 mon", "", "E 22008"},
      {"ts+iv", "2024-01-31", "1 mon", "", "2024-02-29 00:00:00"},
      {"ts+iv", "2023-01-31", "1 mon", "", "2023-02-28 00:00:00"},
      {"ts+iv", "2024-02-29", "1 year", "", "2025-02-28 00:00:00"},
      {"ts+iv", "2024-02-29", "4 years", "", "2028-02-29 00:00:00"},
      {"ts+iv", "2024-02-29", "-1 year", "", "2023-02-28 00:00:00"},
      {"ts+iv", "2024-03-31", "-1 mon", "", "2024-02-29 00:00:00"},
      {"ts+iv", "0001-12-31 23:59:59.999999 BC", "1 usec", "",
       "0001-01-01 00:00:00"},
      {"ts+iv", "0001-01-01", "-1 usec", "", "0001-12-31 23:59:59.999999 BC"},
      {"ts+iv", "0001-12-31 BC", "1 day", "", "0001-01-01 00:00:00"},
      {"ts+iv", "0001-01-31", "-1 mon", "", "0001-12-31 00:00:00 BC"},
      {"ts+iv", "0005-02-29 BC", "4 years", "", "0001-02-29 00:00:00 BC"},
      {"ts+iv", "2024-01-31", "1 mon 1 day -24:00:00", "",
       "2024-02-29 00:00:00"},
      {"ts+iv", "2000-01-01", "2147483647 mons", "", "E 22008"},
      {"ts+iv", "2000-01-01", "2147483647 days", "", "E 22008"},
      {"ts+iv", "2000-01-01", "-2147483648 days", "", "E 22008"},
      {"ts+iv", "2000-01-01", "9223372036854775807 usecs", "", "E 22008"},
      {"ts+iv", "infinity", "-1 day", "", "infinity"},
      {"ts+iv", "infinity", "-infinity", "", "E 22008"},
      {"ts+iv", "infinity", "infinity", "", "infinity"},
      {"ts+iv", "2000-01-01", "infinity", "", "infinity"},
      {"ts+iv", "-infinity", "1 mon", "", "-infinity"},
      {"ts-iv", "2024-03-31", "1 mon", "", "2024-02-29 00:00:00"},
      {"ts-iv", "2024-03-31", "-2147483648 mons", "", "E 22008"},
      {"ts-iv", "2000-01-01", "-2147483648 days", "", "E 22008"},
      {"ts-iv", "2000-01-01", "infinity", "", "-infinity"},
      {"ts-iv", "infinity", "infinity", "", "E 22008"},
      {"ts-iv", "infinity", "-infinity", "", "infinity"},
      {"ts-iv", "4714-11-24 00:00:00 BC", "1 usec", "", "E 22008"},
      // 2. Differences of timestamps, and age.
      {"ts-ts", "294276-12-31 23:59:59.999999", "4714-11-24 00:00:00 BC", "",
       "E 22008"},
      {"ts-ts", "4714-11-24 00:00:00 BC", "294276-12-31 23:59:59.999999", "",
       "E 22008"},
      {"ts-ts", "294276-12-31 23:59:59.999999", "2000-01-01", "",
       "106751982 days 23:59:59.999999"},
      {"ts-ts", "294247-01-10 04:00:54.775807", "2000-01-01", "",
       "106741034 days 04:00:54.775807"},
      {"ts-ts", "2000-01-01 00:00:00", "2000-01-01 23:59:59.999999", "",
       "-23:59:59.999999"},
      {"ts-ts", "infinity", "infinity", "", "E 22008"},
      {"ts-ts", "infinity", "-infinity", "", "infinity"},
      {"ts-ts", "2000-01-01", "infinity", "", "-infinity"},
      {"age", "2024-03-31", "2024-02-29", "", "1 mon 2 days"},
      {"age", "2024-02-29", "2024-03-31", "", "-1 mons -2 days"},
      {"age", "2024-02-29", "2023-02-28", "", "1 year 1 day"},
      {"age", "2023-02-28", "2024-02-29", "", "-1 years -1 days"},
      {"age", "2024-03-01", "2024-01-31", "", "1 mon 1 day"},
      {"age", "2023-03-01", "2023-01-31", "", "1 mon 1 day"},
      {"age", "2024-01-01 00:00:00", "2023-12-31 23:59:59.999999", "",
       "00:00:00.000001"},
      {"age", "2023-12-31 23:59:59.999999", "2024-01-01", "",
       "-00:00:00.000001"},
      {"age", "294276-12-31 23:59:59.999999", "4714-11-24 00:00:00 BC", "",
       "298989 years 1 mon 7 days 23:59:59.999999"},
      {"age", "4714-11-24 00:00:00 BC", "294276-12-31 23:59:59.999999", "",
       "-298989 years -1 mons -7 days -23:59:59.999999"},
      {"age", "0001-01-01", "0001-12-31 BC", "", "1 day"},
      {"age", "infinity", "2000-01-01", "", "infinity"},
      {"age", "infinity", "infinity", "", "E 22008"},
      // 3. Dates, and their casts.
      {"date+int", "5874897-12-31", "0", "", "5874897-12-31"},
      {"date+int", "5874897-12-31", "1", "", "E 22008"},
      {"date+int", "4714-11-24 BC", "-1", "", "E 22008"},
      {"date+int", "2000-01-01", "2147483647", "", "E 22008"},
      {"date+int", "2000-01-01", "-2147483648", "", "E 22008"},
      {"date+int", "infinity", "-1", "", "infinity"},
      {"date+int", "0001-12-31 BC", "1", "", "0001-01-01"},
      {"date-date", "5874897-12-31", "4714-11-24 BC", "", "2147483493"},
      {"date-date", "infinity", "2000-01-01", "", "E 22008"},
      {"date-date", "infinity", "infinity", "", "E 22008"},
      {"date->ts", "294276-12-31", "", "", "294276-12-31 00:00:00"},
      {"date->ts", "294277-01-01", "", "", "E 22008"},
      {"date->ts", "5874897-12-31", "", "", "E 22008"},
      {"date->ts", "4714-11-24 BC", "", "", "4714-11-24 00:00:00 BC"},
      {"date->ts", "infinity", "", "", "infinity"},
      {"date->ts", "-infinity", "", "", "-infinity"},
      {"ts->date", "294276-12-31 23:59:59.999999", "", "", "294276-12-31"},
      {"ts->date", "4714-11-24 00:00:00 BC", "", "", "4714-11-24 BC"},
      {"ts->date", "1999-12-31 23:59:59.999999", "", "", "1999-12-31"},
      {"ts->date", "2000-01-01", "", "", "2000-01-01"},
      {"ts->date", "infinity", "", "", "infinity"},
      {"ts->date", "-infinity", "", "", "-infinity"},
      // 4. The precision of a timestamp: it may pass the end, as PostgreSQL's
      //    does.
      {"ts(p)", "294276-12-31 23:59:59.999999", "0", "",
       "294277-01-01 00:00:00"},
      {"ts(p)", "294276-12-31 23:59:59.999999", "5", "",
       "294277-01-01 00:00:00"},
      {"ts(p)", "1999-12-31 23:59:59.5", "0", "", "1999-12-31 23:59:59"},
      {"ts(p)", "1999-12-31 23:59:58.5", "0", "", "1999-12-31 23:59:58"},
      {"ts(p)", "2000-01-01 00:00:00.5", "0", "", "2000-01-01 00:00:01"},
      {"ts(p)", "2024-02-29 23:59:59.9995", "3", "", "2024-03-01 00:00:00"},
      {"ts(p)", "infinity", "0", "", "infinity"},
      // 5. Times: they wrap at the end of the day.
      {"time+iv", "23:59:59.999999", "1 usec", "", "00:00:00"},
      {"time+iv", "24:00:00", "0", "", "00:00:00"},
      {"time+iv", "24:00:00", "1 usec", "", "00:00:00.000001"},
      {"time+iv", "12:00:00", "1 mon 5 days", "", "12:00:00"},
      {"time+iv", "00:00:00", "-1 usec", "", "23:59:59.999999"},
      {"time+iv", "00:00:00", "9223372036854775807 usecs", "",
       "04:00:54.775807"},
      {"time+iv", "12:00:00", "infinity", "", "E 22008"},
      {"time-iv", "00:00:00", "1 usec", "", "23:59:59.999999"},
      {"time-iv", "00:00:00", "-9223372036854775808 usecs", "",
       "19:59:05.224192"},
      {"time-iv", "24:00:00", "24:00:00", "", "00:00:00"},
      {"time-iv", "12:00:00", "-infinity", "", "E 22008"},
      {"iv->time", "24:00:00", "", "", "00:00:00"},
      {"iv->time", "-00:00:00.000001", "", "", "23:59:59.999999"},
      {"iv->time", "1 mon 25:00:00", "", "", "01:00:00"},
      {"iv->time", "-9223372036854775808 usecs", "", "", "19:59:05.224192"},
      {"iv->time", "infinity", "", "", "E 22008"},
      {"time(p)", "23:59:59.999999", "0", "", "24:00:00"},
      {"time(p)", "23:59:59.999999", "5", "", "24:00:00"},
      {"time(p)", "00:00:00.5", "0", "", "00:00:01"},
      {"time(p)", "24:00:00", "0", "", "24:00:00"},
      // 6. Dates, times and instants from numbers.
      {"make_date", "-4714", "11", "24", "4714-11-24 BC"},
      {"make_date", "-4714", "11", "23", "E 22008"},
      {"make_date", "5874897", "12", "31", "5874897-12-31"},
      {"make_date", "5874898", "1", "1", "E 22008"},
      {"make_date", "0", "1", "1", "E 22008"},
      {"make_date", "-1", "2", "29", "0001-02-29 BC"},
      {"make_date", "-5", "2", "29", "0005-02-29 BC"},
      {"make_date", "1900", "2", "29", "E 22008"},
      {"make_date", "2000", "2", "29", "2000-02-29"},
      {"make_date", "-2147483648", "1", "1", "E 22008"},
      {"make_date", "2147483647", "12", "31", "E 22008"},
      {"make_time", "24", "0", "0", "24:00:00"},
      {"make_time", "24", "0", "0.000001", "E 22008"},
      {"make_time", "23", "59", "60", "24:00:00"},
      {"make_time", "23", "59", "60.0000001", "24:00:00"},
      {"make_time", "23", "59", "59.9999999", "24:00:00"},
      {"make_time", "0", "0", "-0.1", "E 22008"},
      {"make_time", "23", "59", "NaN", "E 22008"},
      {"epoch", "-210866803200", "", "", "4714-11-24 00:00:00 BC"},
      {"epoch", "-210866803201", "", "", "E 22008"},
      {"epoch", "9224318015999.999", "", "", "294276-12-31 23:59:59.997952"},
      {"epoch", "9224318016000", "", "", "E 22008"},
      {"epoch", "Infinity", "", "", "infinity"},
      {"epoch", "-Infinity", "", "", "-infinity"},
      {"epoch", "NaN", "", "", "E 22008"},
      {"epoch", "0.0000005", "", "", "1970-01-01 00:00:00"},
      {"epoch", "1e300", "", "", "E 22008"},
  };

  check(rows, run_move);
}

// Verify date_trunc, date_part and date_bin at the edges. The units at the
// turn of a year, a century and the era, and at the ends of the range.
// 1. date_trunc of timestamps, and of intervals.
// 2. date_part of timestamps, and of intervals.
// 3. date_bin.
TEST_CASE("date_trunc, date_part and date_bin at the edges") {
  static const edge_t rows[] = {
      // 1. date_trunc of timestamps, and of intervals.
      {"trunc", "week", "4714-11-24 00:00:00 BC", "", "4714-11-24 00:00:00 BC"},
      {"trunc", "week", "0001-01-01", "", "0001-01-01 00:00:00"},
      {"trunc", "week", "0001-12-31 BC", "", "0001-12-25 00:00:00 BC"},
      {"trunc", "week", "2000-12-31 23:59:59.999999", "",
       "2000-12-25 00:00:00"},
      {"trunc", "week", "2001-01-01", "", "2001-01-01 00:00:00"},
      {"trunc", "week", "2021-01-03", "", "2020-12-28 00:00:00"},
      {"trunc", "quarter", "4714-11-24 00:00:00 BC", "", "E 22008"},
      {"trunc", "quarter", "0001-01-01", "", "0001-01-01 00:00:00"},
      {"trunc", "quarter", "0001-12-31 BC", "", "0001-10-01 00:00:00 BC"},
      {"trunc", "quarter", "2000-12-31 23:59:59.999999", "",
       "2000-10-01 00:00:00"},
      {"trunc", "quarter", "2001-01-01", "", "2001-01-01 00:00:00"},
      {"trunc", "quarter", "2021-01-03", "", "2021-01-01 00:00:00"},
      {"trunc", "decade", "4714-11-24 00:00:00 BC", "", "E 22008"},
      {"trunc", "decade", "0001-01-01", "", "0001-01-01 00:00:00 BC"},
      {"trunc", "decade", "0001-12-31 BC", "", "0001-01-01 00:00:00 BC"},
      {"trunc", "decade", "2000-12-31 23:59:59.999999", "",
       "2000-01-01 00:00:00"},
      {"trunc", "decade", "2001-01-01", "", "2000-01-01 00:00:00"},
      {"trunc", "decade", "2021-01-03", "", "2020-01-01 00:00:00"},
      {"trunc", "century", "4714-11-24 00:00:00 BC", "", "E 22008"},
      {"trunc", "century", "0001-01-01", "", "0001-01-01 00:00:00"},
      {"trunc", "century", "0001-12-31 BC", "", "0100-01-01 00:00:00 BC"},
      {"trunc", "century", "2000-12-31 23:59:59.999999", "",
       "1901-01-01 00:00:00"},
      {"trunc", "century", "2001-01-01", "", "2001-01-01 00:00:00"},
      {"trunc", "century", "2021-01-03", "", "2001-01-01 00:00:00"},
      {"trunc", "millennium", "4714-11-24 00:00:00 BC", "", "E 22008"},
      {"trunc", "millennium", "0001-01-01", "", "0001-01-01 00:00:00"},
      {"trunc", "millennium", "0001-12-31 BC", "", "1000-01-01 00:00:00 BC"},
      {"trunc", "millennium", "2000-12-31 23:59:59.999999", "",
       "1001-01-01 00:00:00"},
      {"trunc", "millennium", "2001-01-01", "", "2001-01-01 00:00:00"},
      {"trunc", "millennium", "2021-01-03", "", "2001-01-01 00:00:00"},
      {"trunc", "year", "294276-12-31 23:59:59.999999", "",
       "294276-01-01 00:00:00"},
      {"trunc", "year", "4714-11-24 00:00:00 BC", "", "E 22008"},
      {"trunc", "microseconds", "294276-12-31 23:59:59.999999", "",
       "294276-12-31 23:59:59.999999"},
      {"trunc", "milliseconds", "1999-12-31 23:59:59.999999", "",
       "1999-12-31 23:59:59.999"},
      {"trunc", "day", "294276-12-31 23:59:59.999999", "",
       "294276-12-31 00:00:00"},
      {"trunc", "month", "2024-02-29 12:00:00", "", "2024-02-01 00:00:00"},
      {"trunc", "century", "infinity", "", "infinity"},
      {"trunc", "bogus", "2000-01-01", "", "E 22023"},
      {"trunc", "timezone", "2000-01-01", "", "E 0A000"},
      {"trunc", "epoch", "2000-01-01", "", "E 22023"},
      {"trunc iv", "millennium", "-178956970 years -8 mons", "",
       "-178956000 years"},
      {"trunc iv", "year", "-13 mons", "", "-1 years"},
      {"trunc iv", "quarter", "-4 mons", "", "-3 mons"},
      {"trunc iv", "quarter", "2147483647 mons", "", "178956970 years 6 mons"},
      {"trunc iv", "month", "1 mon -1 day", "", "1 mon"},
      {"trunc iv", "day", "-1 day -23:59:59", "", "-1 days"},
      {"trunc iv", "hour", "-01:59:59", "", "-01:00:00"},
      {"trunc iv", "hour", "9223372036854775807 usecs", "", "2562047788:00:00"},
      {"trunc iv", "milliseconds", "-0.0019 secs", "", "-00:00:00.001"},
      {"trunc iv", "week", "1 mon", "", "E 0A000"},
      {"trunc iv", "bogus", "1 mon", "", "E 22023"},
      {"trunc iv", "week", "infinity", "", "E 0A000"},
      {"trunc iv", "day", "infinity", "", "infinity"},
      // 2. date_part of timestamps, and of intervals.
      {"part", "week", "4714-11-24 00:00:00 BC", "", "48"},
      {"part", "week", "0001-12-31 BC", "", "52"},
      {"part", "week", "0001-01-01", "", "1"},
      {"part", "week", "2000-01-02", "", "52"},
      {"part", "week", "2020-12-31 23:59:59.999999", "", "53"},
      {"part", "week", "2021-01-03", "", "53"},
      {"part", "week", "294276-12-31 23:59:59.999999", "", "52"},
      {"part", "isoyear", "4714-11-24 00:00:00 BC", "", "-4714"},
      {"part", "isoyear", "0001-12-31 BC", "", "-1"},
      {"part", "isoyear", "0001-01-01", "", "1"},
      {"part", "isoyear", "2000-01-02", "", "1999"},
      {"part", "isoyear", "2020-12-31 23:59:59.999999", "", "2020"},
      {"part", "isoyear", "2021-01-03", "", "2020"},
      {"part", "isoyear", "294276-12-31 23:59:59.999999", "", "294276"},
      {"part", "isodow", "4714-11-24 00:00:00 BC", "", "1"},
      {"part", "isodow", "0001-12-31 BC", "", "7"},
      {"part", "isodow", "0001-01-01", "", "1"},
      {"part", "isodow", "2000-01-02", "", "7"},
      {"part", "isodow", "2020-12-31 23:59:59.999999", "", "4"},
      {"part", "isodow", "2021-01-03", "", "7"},
      {"part", "isodow", "294276-12-31 23:59:59.999999", "", "7"},
      {"part", "dow", "4714-11-24 00:00:00 BC", "", "1"},
      {"part", "dow", "0001-12-31 BC", "", "0"},
      {"part", "dow", "0001-01-01", "", "1"},
      {"part", "dow", "2000-01-02", "", "0"},
      {"part", "dow", "2020-12-31 23:59:59.999999", "", "4"},
      {"part", "dow", "2021-01-03", "", "0"},
      {"part", "dow", "294276-12-31 23:59:59.999999", "", "0"},
      {"part", "doy", "4714-11-24 00:00:00 BC", "", "328"},
      {"part", "doy", "0001-12-31 BC", "", "366"},
      {"part", "doy", "0001-01-01", "", "1"},
      {"part", "doy", "2000-01-02", "", "2"},
      {"part", "doy", "2020-12-31 23:59:59.999999", "", "366"},
      {"part", "doy", "2021-01-03", "", "3"},
      {"part", "doy", "294276-12-31 23:59:59.999999", "", "366"},
      {"part", "julian", "4714-11-24 00:00:00 BC", "", "0"},
      {"part", "julian", "0001-12-31 BC", "", "1721425"},
      {"part", "julian", "0001-01-01", "", "1721426"},
      {"part", "julian", "2000-01-02", "", "2451546"},
      {"part", "julian", "2020-12-31 23:59:59.999999", "", "2459216"},
      {"part", "julian", "2021-01-03", "", "2459218"},
      {"part", "julian", "294276-12-31 23:59:59.999999", "", "109203528"},
      {"part", "century", "4714-11-24 00:00:00 BC", "", "-48"},
      {"part", "century", "0001-12-31 BC", "", "-1"},
      {"part", "century", "0001-01-01", "", "1"},
      {"part", "century", "2000-01-02", "", "20"},
      {"part", "century", "2020-12-31 23:59:59.999999", "", "21"},
      {"part", "century", "2021-01-03", "", "21"},
      {"part", "century", "294276-12-31 23:59:59.999999", "", "2943"},
      {"part", "decade", "4714-11-24 00:00:00 BC", "", "-472"},
      {"part", "decade", "0001-12-31 BC", "", "0"},
      {"part", "decade", "0001-01-01", "", "0"},
      {"part", "decade", "2000-01-02", "", "200"},
      {"part", "decade", "2020-12-31 23:59:59.999999", "", "202"},
      {"part", "decade", "2021-01-03", "", "202"},
      {"part", "decade", "294276-12-31 23:59:59.999999", "", "29427"},
      {"part", "millennium", "4714-11-24 00:00:00 BC", "", "-5"},
      {"part", "millennium", "0001-12-31 BC", "", "-1"},
      {"part", "millennium", "0001-01-01", "", "1"},
      {"part", "millennium", "2000-01-02", "", "2"},
      {"part", "millennium", "2020-12-31 23:59:59.999999", "", "3"},
      {"part", "millennium", "2021-01-03", "", "3"},
      {"part", "millennium", "294276-12-31 23:59:59.999999", "", "295"},
      {"part", "epoch", "4714-11-24 00:00:00 BC", "", "-210866803200"},
      {"part", "epoch", "0001-12-31 BC", "", "-62135683200"},
      {"part", "epoch", "0001-01-01", "", "-62135596800"},
      {"part", "epoch", "2000-01-02", "", "946771200"},
      {"part", "epoch", "2020-12-31 23:59:59.999999", "", "1609459199.999999"},
      {"part", "epoch", "2021-01-03", "", "1609632000"},
      {"part", "epoch", "294276-12-31 23:59:59.999999", "", "9224318016000"},
      {"part", "year", "0001-12-31 BC", "", "-1"},
      {"part", "second", "2000-01-01 23:59:59.999999", "", "59.999999"},
      {"part", "milliseconds", "2000-01-01 23:59:59.999999", "", "59999.999"},
      {"part", "microseconds", "2000-01-01 23:59:59.999999", "", "59999999"},
      {"part", "quarter", "2024-12-31", "", "4"},
      {"part", "timezone", "2000-01-01", "", "E 0A000"},
      {"part", "bogus", "2000-01-01", "", "E 22023"},
      {"part iv", "quarter", "11 mons", "", "4"},
      {"part iv", "quarter", "-1 mon", "", "-1"},
      {"part iv", "quarter", "-11 mons", "", "-4"},
      {"part iv", "quarter", "2147483647 mons", "", "3"},
      {"part iv", "month", "-13 mons", "", "-1"},
      {"part iv", "year", "-13 mons", "", "-1"},
      {"part iv", "decade", "-19 years", "", "-1"},
      {"part iv", "century", "-199 years", "", "-1"},
      {"part iv", "millennium", "-1999 years", "", "-1"},
      {"part iv", "week", "-13 days", "", "-1"},
      {"part iv", "epoch", "-2147483648 mons", "", "-5.647452497208e+15"},
      {"part iv", "epoch", "2147483647 mons", "", "5.647452494616e+15"},
      {"part iv", "epoch", "1 year 1 mon", "", "34149600"},
      {"part iv", "hour", "-9223372036854775808 usecs", "", "-2562047788"},
      {"part iv", "second", "-00:00:59.999999", "", "-59.999999"},
      {"part iv", "dow", "1 day", "", "E 0A000"},
      {"part iv", "timezone", "1 day", "", "E 0A000"},
      // 3. date_bin.
      {"bin", "15 mins", "2000-01-01 00:14:59.999999", "2000-01-01",
       "2000-01-01 00:00:00"},
      {"bin", "15 mins", "1999-12-31 23:59:59.999999", "2000-01-01",
       "1999-12-31 23:45:00"},
      {"bin", "15 mins", "2000-01-01", "2000-01-01", "2000-01-01 00:00:00"},
      {"bin", "7 days", "1999-12-31", "2000-01-03", "1999-12-27 00:00:00"},
      {"bin", "1 usec", "294276-12-31 23:59:59.999999",
       "4714-11-24 00:00:00 BC", "E 22008"},
      {"bin", "1 day", "294276-12-31 23:59:59.999999", "2000-01-01",
       "294276-12-31 00:00:00"},
      {"bin", "1 day", "4714-11-24 00:00:00 BC", "2000-01-01",
       "4714-11-24 00:00:00 BC"},
      {"bin", "1 day", "4714-11-24 00:00:00 BC", "2000-01-01 12:00:00",
       "E 22008"},
      {"bin", "9223372036854775807 usecs", "1999-12-31", "2000-01-01",
       "E 22008"},
      {"bin", "1 mon", "2000-01-01", "2000-01-01", "E 0A000"},
      {"bin", "0", "2000-01-01", "2000-01-01", "E 22008"},
      {"bin", "-1 day", "2000-01-01", "2000-01-01", "E 22008"},
      {"bin", "infinity", "2000-01-01", "2000-01-01", "E 22008"},
      {"bin", "1 day", "infinity", "2000-01-01", "infinity"},
      {"bin", "1 day", "2000-01-01", "infinity", "E 22008"},
      {"bin", "2147483647 days", "2000-01-01", "2000-01-01", "E 22008"},
  };

  check(rows, run_unit);
}

// Verify timestamptz at the changes of a zone. New York: the gap and the fold
// of 2024, the local mean time of 1883, and the ends of the range. Instants
// are in UTC.
// 1. A local time to its instant: one in the gap takes the offset before it,
//    and one in the fold is the second.
// 2. An instant to its local time.
// 3. A day is a day of the zone, and 24 hours are not.
// 4. date_trunc, date_part and age, in the zone.
TEST_CASE("timestamptz at the changes of a zone") {
  static const edge_t rows[] = {
      // 1. A local time to its instant: one in the gap takes the offset
      //    before it, and one in the fold is the second.
      {"local->utc", "2024-03-10 01:59:59.999999", "", "",
       "2024-03-10 06:59:59.999999"},
      {"local->utc", "2024-03-10 02:00:00", "", "", "2024-03-10 07:00:00"},
      {"local->utc", "2024-03-10 02:30:00", "", "", "2024-03-10 07:30:00"},
      {"local->utc", "2024-03-10 02:59:59.999999", "", "",
       "2024-03-10 07:59:59.999999"},
      {"local->utc", "2024-03-10 03:00:00", "", "", "2024-03-10 07:00:00"},
      {"local->utc", "2024-11-03 00:59:59", "", "", "2024-11-03 04:59:59"},
      {"local->utc", "2024-11-03 01:00:00", "", "", "2024-11-03 06:00:00"},
      {"local->utc", "2024-11-03 01:59:59.999999", "", "",
       "2024-11-03 06:59:59.999999"},
      {"local->utc", "2024-11-03 02:00:00", "", "", "2024-11-03 07:00:00"},
      {"local->utc", "1883-11-18 12:03:57", "", "", "1883-11-18 17:03:57"},
      {"local->utc", "1883-11-18 12:03:58", "", "", "1883-11-18 17:03:58"},
      {"local->utc", "1883-11-18 11:59:59", "", "", "1883-11-18 16:56:01"},
      {"local->utc", "2037-11-01 01:30:00", "", "", "2037-11-01 06:30:00"},
      {"local->utc", "2100-03-14 02:30:00", "", "", "2100-03-14 07:30:00"},
      {"local->utc", "4714-11-24 00:00:00 BC", "", "",
       "4714-11-24 04:56:02 BC"},
      {"local->utc", "294276-12-31 23:59:59.999999", "", "", "E 22008"},
      {"local->utc", "294276-12-31 18:59:59.999999", "", "",
       "294276-12-31 23:59:59.999999"},
      {"local->utc", "294276-12-31 19:00:00", "", "", "E 22008"},
      {"local->utc", "infinity", "", "", "infinity"},
      // 2. An instant to its local time.
      {"utc->local", "2024-03-10 06:59:59.999999", "", "",
       "2024-03-10 01:59:59.999999"},
      {"utc->local", "2024-03-10 07:00:00", "", "", "2024-03-10 03:00:00"},
      {"utc->local", "2024-11-03 05:59:59", "", "", "2024-11-03 01:59:59"},
      {"utc->local", "2024-11-03 06:00:00", "", "", "2024-11-03 01:00:00"},
      {"utc->local", "1883-11-18 17:00:00", "", "", "1883-11-18 12:00:00"},
      {"utc->local", "1883-11-18 16:59:59", "", "", "1883-11-18 12:03:57"},
      {"utc->local", "4714-11-24 00:00:00 BC", "", "", "E 22008"},
      {"utc->local", "4714-11-24 04:56:02 BC", "", "",
       "4714-11-24 00:00:00 BC"},
      {"utc->local", "294276-12-31 23:59:59.999999", "", "",
       "294276-12-31 18:59:59.999999"},
      {"utc->local", "-infinity", "", "", "-infinity"},
      // 3. A day is a day of the zone, and 24 hours are not.
      {"tz+iv", "2024-03-09 07:30:00", "1 day", "", "2024-03-10 07:30:00"},
      {"tz+iv", "2024-03-09 07:30:00", "24:00:00", "", "2024-03-10 07:30:00"},
      {"tz+iv", "2024-02-10 07:30:00", "1 mon", "", "2024-03-10 07:30:00"},
      {"tz+iv", "2024-03-10 06:30:00", "1 usec", "",
       "2024-03-10 06:30:00.000001"},
      {"tz+iv", "2024-11-02 05:30:00", "1 day", "", "2024-11-03 06:30:00"},
      {"tz+iv", "2024-11-02 05:30:00", "24:00:00", "", "2024-11-03 05:30:00"},
      {"tz+iv", "2024-11-03 05:30:00", "1 day", "", "2024-11-04 06:30:00"},
      {"tz+iv", "2024-11-03 06:30:00", "0", "", "2024-11-03 06:30:00"},
      {"tz+iv", "2024-11-03 06:30:00", "1 day -24:00:00", "",
       "2024-11-03 06:30:00"},
      {"tz+iv", "2024-02-01 04:59:59", "1 mon", "", "2024-03-01 04:59:59"},
      {"tz+iv", "294276-12-31 23:59:59.999999", "1 usec", "", "E 22008"},
      {"tz+iv", "294276-12-31 23:59:59.999999", "1 mon", "", "E 22008"},
      {"tz+iv", "4714-11-24 00:00:00 BC", "1 day", "",
       "4714-11-25 00:00:00 BC"},
      {"tz+iv", "4714-11-25 05:00:00 BC", "-1 day", "",
       "4714-11-24 05:00:00 BC"},
      {"tz+iv", "4714-11-24 00:00:00 BC", "-1 day", "", "E 22008"},
      {"tz+iv", "infinity", "1 day", "", "infinity"},
      {"tz+iv", "infinity", "-infinity", "", "E 22008"},
      {"tz-iv", "2024-03-11 06:30:00", "1 day", "", "2024-03-10 07:30:00"},
      {"tz-iv", "2024-03-11 06:30:00", "24:00:00", "", "2024-03-10 06:30:00"},
      {"tz-iv", "2024-11-04 06:30:00", "1 day", "", "2024-11-03 06:30:00"},
      {"tz-iv", "2024-04-10 06:30:00", "1 mon", "", "2024-03-10 07:30:00"},
      {"tz-iv", "4714-11-24 00:00:00 BC", "1 usec", "", "E 22008"},
      {"tz-iv", "2000-01-01", "-2147483648 mons", "", "E 22008"},
      // 4. date_trunc, date_part and age, in the zone.
      {"tz trunc", "day", "2024-03-10 07:30:00", "", "2024-03-10 05:00:00"},
      {"tz trunc", "hour", "2024-03-10 07:30:00", "", "2024-03-10 07:00:00"},
      {"tz trunc", "day", "2024-11-03 06:30:00", "", "2024-11-03 04:00:00"},
      {"tz trunc", "hour", "2024-11-03 05:30:00", "", "2024-11-03 05:00:00"},
      {"tz trunc", "hour", "2024-11-03 06:30:00", "", "2024-11-03 06:00:00"},
      {"tz trunc", "week", "2024-03-11 03:00:00", "", "2024-03-04 05:00:00"},
      {"tz trunc", "month", "2024-11-30 12:00:00", "", "2024-11-01 04:00:00"},
      {"tz trunc", "year", "2024-01-01 04:59:59", "", "2023-01-01 05:00:00"},
      {"tz trunc", "century", "2001-01-01 04:59:59", "", "1901-01-01 05:00:00"},
      {"tz trunc", "hour", "1883-11-18 16:59:59", "", "1883-11-18 16:56:02"},
      {"tz trunc", "day", "4714-11-24 00:00:00 BC", "", "E 22008"},
      {"tz part", "timezone", "2024-03-10 06:59:59", "", "-18000"},
      {"tz part", "timezone", "2024-03-10 07:00:00", "", "-14400"},
      {"tz part", "timezone", "1883-11-18 16:59:59", "", "-17762"},
      {"tz part", "timezone_hour", "1883-11-18 16:59:59", "", "-4"},
      {"tz part", "timezone_minute", "1883-11-18 16:59:59", "", "-56"},
      {"tz part", "hour", "2024-11-03 05:30:00", "", "1"},
      {"tz part", "hour", "2024-11-03 06:30:00", "", "1"},
      {"tz part", "dow", "2024-03-10 04:59:59", "", "6"},
      {"tz part", "doy", "2024-01-01 04:59:59", "", "365"},
      {"tz part", "epoch", "2024-03-10 07:00:00", "", "1710054000"},
      {"tz age", "2024-03-11 04:00:00", "2024-03-10 05:00:00", "", "1 day"},
      {"tz age", "2024-11-04 05:00:00", "2024-11-03 04:00:00", "", "1 day"},
      {"tz age", "2024-11-03 06:30:00", "2024-11-03 05:30:00", "", "00:00:00"},
  };

  check(rows, run_zone);
}

// Verify RANGE offsets of a time at the edges. in_range() of time: the value
// is no more than the base plus the offset; an offset below zero is refused.
// 1. The end is part of the range; 24:00:00 is a time, and a sum that
//    overflows is past each time.
// 2. An offset below zero is an error, as is minus infinity.
TEST_CASE("RANGE offsets of a time at the edges") {
  static const edge_t rows[] = {
      // 1. The end is part of the range; 24:00:00 is a time, and a sum that
      //    overflows is past each time.
      {"time in_range", "12:00:00", "11:00:00", "01:00:00", "true"},
      {"time in_range", "12:00:00.000001", "11:00:00", "01:00:00", "false"},
      {"time in_range", "24:00:00", "23:59:59.999999", "1 usec", "true"},
      {"time in_range", "24:00:00", "23:59:59", "0", "false"},
      {"time in_range", "00:00:00", "24:00:00", "9223372036854775807 usecs",
       "true"},
      // 2. An offset below zero is an error, as is minus infinity.
      {"time in_range", "00:00:00", "00:00:00", "-1 usec", "E 22013"},
      {"time in_range", "00:00:00", "00:00:00", "infinity", "true"},
      {"time in_range", "00:00:00", "00:00:00", "-infinity", "E 22013"},
      {"time in_range", "23:00:00", "00:00:00", "1 day", "false"},
  };

  check(rows, run_range);
}
