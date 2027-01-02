/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * dtzone.cc -- ty_dtzone_default, the zone hooks of a host that has no zones
 * and no abbreviations of its own: see ty_timezone.h.
 */

#include "ty_datetime_text.h"
#include "ty_timezone.h"

#include <string.h>

namespace {

/*
 * An abbreviation of the session's zone, or "z", which is UTC.
 * 1. "z" is no zone's abbreviation, and no zone has that name, but ISO 8601
 *    writes UTC so.
 * 2. A word that the session's zone uses with one meaning is a fixed offset.
 * 3. One that it uses with more than one depends on the date: the zone.
 */
int default_abbrev(void *, int, const char *lowtoken, int *type, int *offset,
                   const void **tz, ty_dtin_extra_t *) {
  const ty_tz_t *session = ty_session_zone();
  int fixed, west, isdst;

  *type = TY_ABBREV_NONE;
  *offset = 0;
  *tz = nullptr;
  if (0 == strcmp(lowtoken, "z")) {
    *type = TY_ABBREV_TZ;
  } else if (nullptr != session &&
             ty_tz_abbrev_is_known(session, lowtoken, &fixed, &west, &isdst)) {
    if (fixed) {
      *type = isdst ? TY_ABBREV_DTZ : TY_ABBREV_TZ;
      *offset = -west;
    } else {
      *type = TY_ABBREV_DYNTZ;
      *tz = session;
    }
  }
  return 0;
}

/* The zone of a name, in ty's database. */
const void *default_zone(void *, const char *name) { return ty_tz_find(name); }

/* Whether the zone has one offset at all times. */
int default_zone_fixed(void *, const void *tz, long *gmtoff) {
  return ty_tz_fixed_offset(static_cast<const ty_tz_t *>(tz), gmtoff);
}

/*
 * The local time a hook is asked about, with today's date if it has none:
 * false if it has none, and the thread has no transaction time.
 */
bool with_date(const ty_tm_t *in, ty_tm_t *tm) {
  *tm = *in;
  if (0 == in->mday) {
    int32_t fsec;

    if (0 != ty_xact_now(tm, &fsec, nullptr)) {
      return false;
    }
    tm->hour = in->hour;
    tm->min = in->min;
    tm->sec = in->sec;
  }
  return true;
}

/* The one offset of a zone, in seconds west, or 0 if it has more. */
int fixed_west(const ty_tz_t *zone) {
  long east;

  return ty_tz_fixed_offset(zone, &east) ? static_cast<int>(-east) : 0;
}

/* The offset of a zone, or of the session's, at a local time. */
int default_offset(void *, const ty_tm_t *in, const void *tz) {
  const ty_tz_t *zone =
      nullptr != tz ? static_cast<const ty_tz_t *>(tz) : ty_session_zone();
  ty_tm_t tm;

  if (nullptr == zone) {
    return 0;
  }
  if (!with_date(in, &tm)) {
    return fixed_west(zone);
  }
  return ty_tz_offset_for_local(zone, &tm, nullptr, nullptr);
}

/* The offset of an abbreviation of the zone tz at a local time. */
int default_abbrev_offset(void *, const ty_tm_t *in, const char *abbrev,
                          const void *tz) {
  const ty_tz_t *zone = static_cast<const ty_tz_t *>(tz);
  ty_tm_t tm;
  int isdst;

  if (!with_date(in, &tm)) {
    return fixed_west(zone);
  }
  return ty_tz_abbrev_offset(zone, &tm, abbrev, &isdst);
}

} // namespace

const ty_dtzone_t ty_dtzone_default = {nullptr,        default_abbrev,
                                       default_zone,   default_zone_fixed,
                                       default_offset, default_abbrev_offset};
