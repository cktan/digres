/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * ty_datetime_text.h -- the text of date, time, timestamp and interval, in
 * and out, as PostgreSQL's datetime.c reads and writes it. Their arithmetic
 * is in ty_datetime.h, which does not need this.
 */
#ifndef TY_DATETIME_TEXT_H
#define TY_DATETIME_TEXT_H

#include <stddef.h>
#include <stdint.h>

#include "ty_datetime.h"
#include "ty_interval.h"

/*
 * The text of date, time, timestamp and interval, written by the settings
 * the host passes in: a date style, a date order and an interval style
 * (ty_intstyle_t, in ty_interval.h), whose
 * values are PostgreSQL's. The result is written to out, which must have
 * TY_DATETIME_TEXT_MAX bytes, with a NUL; the length is returned. (The
 * special values, infinity, are the host's.)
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
 * no zone name is known. ty_dtzone_default has ty's zones. The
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

/*
 * The zone hooks (ty_dtzone_t) of a host that uses ty's zones and has no
 * abbreviations of its own, for ty_timestamptz_parse and the like:
 *   - The session's zone is ty_session_zone; with none, it is UTC.
 *   - A zone's name is one that ty_tz_find knows.
 *   - An abbreviation is one that the session's zone has used, or "Z", UTC.
 *     PostgreSQL's table of abbreviations is a setting, and is not here.
 *   - A time of day with no date has the offset of the transaction's date
 *     (ty_xact_now). With no transaction time, it has the zone's one offset,
 *     or that of UTC if the zone has more than one.
 * A host that passes NULL for the hooks still has no zones.
 */
extern const ty_dtzone_t ty_dtzone_default;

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

#endif /* TY_DATETIME_TEXT_H */
