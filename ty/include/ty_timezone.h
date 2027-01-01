/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * ty_timezone.h -- time zones: the rules of the IANA database, from the data
 * that ty holds (src/tzdata.cc, ../TZDATA.md), with no file and no setting
 * of the host. The code is PostgreSQL's (src/timezone/localtime.c and
 * pgtz.c, with datetime.c's DetermineTimeZoneOffset), moved with its notice
 * into src/timezone.cc.
 *
 * A zone is found by its name, in any case ("america/new_york"), or by a
 * POSIX spec ("EST5EDT", "UTC+3"), as PostgreSQL's pg_tzset does. A zone
 * found stays good until the process ends: the host may keep the pointer.
 * The calls are safe for many threads. A lookup by name takes a lock and
 * copies the name: a host that asks often keeps the pointer.
 *
 * Offsets are in seconds. An "east" offset is the ISO sign, positive east of
 * Greenwich; a "west" offset is PostgreSQL's, as DetermineTimeZoneOffset
 * gives it. A year is the full year, as in a ty_tm_t.
 */
#ifndef TY_TIMEZONE_H
#define TY_TIMEZONE_H

#include <stddef.h>
#include <stdint.h>

#include "ty.h"
#include "ty_datetime.h"

typedef struct ty_tz_t ty_tz_t;

/* A UTC instant in a zone: the fields, the offset, and the abbreviation. */
typedef struct ty_tz_local_t {
  int32_t year, mon, mday, hour, min, sec; /* mon 1 to 12 */
  int32_t wday;                            /* 0 is Sunday */
  int32_t yday;                            /* 0 is January 1st */
  int32_t isdst;
  int32_t gmtoff;     /* seconds east of Greenwich */
  const char *abbrev; /* good as long as the zone is: always */
} ty_tz_local_t;

/*
 * The most zones made from a POSIX spec or an offset that the process keeps.
 * A zone is about 23 KB and is never freed, and a spec's text can be
 * anything, so the number has a limit. The database's zones do not count,
 * nor those of an offset of whole quarter hours, which are some 1,340.
 */
#define TY_TZ_SPECS_MAX 1000

/*
 * The zone named name (pg_tzset). NULL, with the thread's error, if there is
 * none: TY_ERR_INVALID; or if name is a new POSIX spec and the process has
 * TY_TZ_SPECS_MAX of them: TY_ERR_LIMIT.
 */
const ty_tz_t *ty_tz_find(const char *name);

/*
 * A zone with the one offset, west of Greenwich (pg_tzset_offset). NULL, with
 * ty_tz_find's errors, if the offset is out of range, or if it is new, is not
 * of whole quarter hours, and the process has TY_TZ_SPECS_MAX zones.
 */
const ty_tz_t *ty_tz_from_offset(long west);

/* The name of the zone, in the case of the database. */
const char *ty_tz_name(const ty_tz_t *tz);

/*
 * The UTC instant t (seconds since 1970) in the zone (pg_localtime): 0, or -1
 * with TY_ERR_RANGE ("timestamp out of range") if it does not fit.
 */
int ty_tz_localtime(const ty_tz_t *tz, int64_t t, ty_tz_local_t *out);

/*
 * The offset in the zone at the local time tm, west of Greenwich, and in
 * *isdst whether it is daylight time (DetermineTimeZoneOffset). A time that a
 * transition skips takes the offset before it, and one it repeats the offset
 * after it. A date out of range is UTC: 0, not daylight. *utc, if not NULL,
 * is the instant, in seconds since 1970 (0 for a date out of range).
 */
int ty_tz_offset_for_local(const ty_tz_t *tz, const ty_tm_t *tm, int *isdst,
                           int64_t *utc);

/*
 * The offset, west of Greenwich, to give a dynamic abbreviation at the local
 * time tm (DetermineTimeZoneAbbrevOffset): that of the abbreviation in the
 * zone, if the zone ever used it, else the zone's own at that time.
 * The abbreviation is in any case.
 */
int ty_tz_abbrev_offset(const ty_tz_t *tz, const ty_tm_t *tm, const char *abbr,
                        int *isdst);

/*
 * The offset, west of Greenwich, the zone gave the abbreviation at or before
 * the UTC instant t (or the first after it, if never before); 1 if it is
 * known in the zone, 0 if not (DetermineTimeZoneAbbrevOffsetInternal).
 */
int ty_tz_abbrev_at(const ty_tz_t *tz, int64_t t, const char *abbr,
                    int *offset_west, int *isdst);

/*
 * Whether the abbreviation is one of the zone's, in any case: 1 or 0
 * (TimeZoneAbbrevIsKnown). *fixed says whether it has the same meaning
 * wherever the zone uses it; *offset is west of Greenwich, as above.
 */
int ty_tz_abbrev_is_known(const ty_tz_t *tz, const char *abbr, int *fixed,
                          int *offset_west, int *isdst);

/*
 * Whether the zone has one offset at all times (pg_get_timezone_offset): 1
 * and *east, or 0.
 */
int ty_tz_fixed_offset(const ty_tz_t *tz, long *east);

/*
 * The data of the zones. The release of the database ("2026c"), the number
 * of names, and the name at an index (in order of the lower-case name).
 */
const char *ty_tz_data_version(void);
unsigned ty_tz_name_count(void);
const char *ty_tz_name_at(unsigned i);

/*
 * timestamptz operations that need a zone. A timestamptz is the UTC instant,
 * as a timestamp is: microseconds since 2000-01-01. Each call takes the zone
 * (the session's, or the one asked for), and a failure is -1 with
 * TY_ERR_RANGE and PostgreSQL's message. The infinities pass through.
 */

/*
 * The local fields of the instant ts in the zone (timestamp2tm with a
 * zone): the fields, the microseconds, the offset west of Greenwich, whether
 * it is daylight time, and the abbreviation (valid as long as the zone is).
 * abbrev and isdst may be NULL.
 */
int ty_timestamptz_to_local(const ty_tz_t *tz, int64_t ts, ty_tm_t *tm,
                            int32_t *fsec, int *west, int *isdst,
                            const char **abbrev);

/*
 * timestamp to timestamptz: the local time in the zone as the instant
 * (timestamp2timestamptz_opt_overflow). A result out of range is, if
 * overflow is not NULL, an infinity with *overflow -1 or 1, else an error.
 */
int ty_timestamp_to_timestamptz(const ty_tz_t *tz, int64_t ts, int64_t *out,
                                int *overflow);

/* timestamptz to timestamp: the local time in the zone (timestamptz2timestamp).
 */
int ty_timestamptz_to_timestamp(const ty_tz_t *tz, int64_t ts, int64_t *out);

/*
 * date to timestamptz: midnight in the zone (date2timestamptz_opt_overflow).
 * A date with no timestamp, or whose midnight in the zone is out of range,
 * is as above, with the message "date out of range for timestamp".
 */
int ty_date_to_timestamptz(const ty_tz_t *tz, int32_t d, int64_t *out,
                           int *overflow);

/* timestamptz to date: the date in the zone (timestamptz_date). */
int ty_timestamptz_to_date(const ty_tz_t *tz, int64_t ts, int32_t *out);

/*
 * timestamptz + interval and - interval, in the zone (timestamptz_pl_interval
 * and _mi_interval): the months are added to the local time, then the days,
 * each time finding the offset of the new local time, so that a day is a day
 * of the clock across a change of daylight time; then the microseconds, in
 * UTC. An infinite interval makes an infinity, as for a timestamp.
 */
int ty_timestamptz_add_interval(const ty_tz_t *tz, int64_t ts,
                                const ty_interval_t *span, int64_t *out);
int ty_timestamptz_sub_interval(const ty_tz_t *tz, int64_t ts,
                                const ty_interval_t *span, int64_t *out);

/*
 * date_trunc of a timestamptz in the zone (timestamptz_trunc_internal): the
 * local time is cut at the unit (a code of ty_datetime_unit), and for a day
 * or a longer unit the offset is found again for the new local time.
 */
int ty_timestamptz_trunc(const ty_tz_t *tz, ty_unit_t code, int64_t ts,
                         int64_t *out);

/*
 * extract and date_part of a finite timestamptz in the zone: the units of
 * the local time, the zone's own (timezone, timezone_hour, timezone_minute),
 * and epoch, which is the instant. reserved is as for ty_timestamp_part.
 */
int ty_timestamptz_part(const ty_tz_t *tz, bool reserved, ty_unit_t code,
                        int64_t ts, ty_part_t *out);

/*
 * age of two timestamptz in the zone (timestamptz_age): the symbolic
 * difference of the local times, with the sign from the instants.
 */
int ty_timestamptz_age(const ty_tz_t *tz, int64_t a, int64_t b,
                       ty_interval_t *out);

/*
 * PostgreSQL's own shapes, for a host whose code is PostgreSQL's (digres).
 * A ty_tz_pgtm_t is PostgreSQL's pg_tm: the month counts from 0 and the year
 * from 1900, as in the IANA library.
 */
typedef struct ty_tz_pgtm_t {
  int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday,
      tm_isdst;
  long tm_gmtoff;      /* seconds east of Greenwich */
  const char *tm_zone; /* the abbreviation */
} ty_tz_pgtm_t;

/*
 * pg_localtime: the UTC instant *t in the zone, or NULL if it does not fit.
 * The result is in storage of the calling thread, good until its next call.
 */
const ty_tz_pgtm_t *ty_tz_localtime_pg(const ty_tz_t *tz, const int64_t *t);

/*
 * pg_get_next_timezone_abbrev: the abbreviations a zone uses, one at a time.
 * *indx is zero at the first call; do not touch it between calls. NULL when
 * there are no more.
 */
const char *ty_tz_next_abbrev(const ty_tz_t *tz, int *indx);

/*
 * The bytes of the zone file of a zone (in any case), as zic wrote it, for a
 * host that has its own reader of that format. canonname, if not NULL, gets
 * the name in the database's case: it must have room for 256 bytes. 1 if
 * there is such a zone, else 0. The bytes stay good as long as the data.
 */
int ty_tz_file(const char *name, char *canonname, const unsigned char **data,
               size_t *size);

/*
 * Use a pack of zones the host holds, as one it mapped from a file, in place
 * of ty's own. ty checks its magic number, its format version, its size and
 * its checksum. It must be called before the first zone is found, and the
 * memory must stay good for the life of the process. 0, or -1 with
 * TY_ERR_INVALID if it is not a good pack or a zone was found.
 */
int ty_tz_use_data(const void *pack, size_t size);

/*
 * The session's zone, a setting of the calling thread, as the alloc and free
 * functions are (ty_set_alloc). The host sets it where its time zone setting
 * changes, and ty reads it for the operations of "the session's zone": the
 * time of the transaction as local fields, CURRENT_TIME and the like. NULL
 * means none. The zone must stay valid while it is set.
 */
void ty_set_session_zone(const ty_tz_t *tz);
const ty_tz_t *ty_session_zone(void);

/*
 * The start time of the transaction (ty_xact_start) in the session's zone
 * (GetCurrentTimeUsec): the fields, the microseconds, and the offset west of
 * Greenwich. west may be NULL. It fails with TY_ERR_INVALID if the thread has
 * no transaction time, or no session zone.
 */
int ty_xact_now(ty_tm_t *tm, int32_t *fsec, int *west);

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

/*
 * CURRENT_DATE, CURRENT_TIME(n) and LOCALTIME(n): the time of the transaction
 * (ty_xact_start) in the session's zone, as the date, as a timetz with the
 * zone's offset, and as a time. A typmod of 0 or more rounds the time to that
 * many digits (ty_time_adjust_typmod); below 0 leaves it. They fail as
 * ty_xact_now does. The fields are kept for the instant and the zone, so a
 * call for each row costs a compare.
 */
int ty_current_date(int32_t *out);
int ty_current_time(int32_t typmod, ty_timetz_t *out);
int ty_local_time(int32_t typmod, int64_t *out);

/*
 * time to timetz (time_timetz): the time of day with the offset of the
 * session's zone at that time of day on today's date, today being that of the
 * transaction in the zone (ty_xact_now). It fails as ty_xact_now does.
 */
int ty_time_to_timetz(int64_t time, ty_timetz_t *out);

/*
 * timestamptz to timetz (timestamptz_timetz): the local time of day of the
 * instant in the zone, with the zone's offset then. The caller, which has the
 * infinities, answers NULL for them. A failure is -1 with TY_ERR_RANGE and
 * "timestamp out of range".
 */
int ty_timestamptz_to_timetz(const ty_tz_t *tz, int64_t ts, ty_timetz_t *out);

/*
 * timetz AT TIME ZONE: the same instant of the day at another offset, west of
 * Greenwich: the time of day moves by the difference of the offsets, round the
 * day, and the zone is the new offset. A fixed offset, as a zone name that is
 * one or an interval, uses ty_timetz_at_offset. The host reads the zone's name
 * (its abbreviations are a setting) and passes what it found:
 *   - ty_timetz_at_zone: a zone; its offset is the one it has at the start of
 *     the transaction (ty_xact_start).
 *   - ty_timetz_at_abbrev: a dynamic abbreviation, as "EST" in a zone that
 *     used it: the offset the zone gave it at the start of the transaction
 *     (DetermineTimeZoneAbbrevOffsetTS); the zone's own offset if it never
 *     did.
 * The two fail as ty_xact_start does, and with TY_ERR_RANGE and "timestamp out
 * of range" for an instant out of range.
 */
int ty_timetz_at_offset(const ty_timetz_t *t, int west, ty_timetz_t *out);
int ty_timetz_at_zone(const ty_timetz_t *t, const ty_tz_t *tz,
                      ty_timetz_t *out);
int ty_timetz_at_abbrev(const ty_timetz_t *t, const ty_tz_t *tz,
                        const char *abbrev, ty_timetz_t *out);

#endif
