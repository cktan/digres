/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_dtzone.cc -- ty_dtzone_default, the zone hooks of a host that has none
 * of its own (ty_timezone.h).
 */

#include <string>

#include "doctest.h"
#include "ty_datetime_text.h"
#include "ty_timezone.h"

namespace {

/* The session's zone and the transaction's clock, for the life of this. */
struct session_t {
  int64_t clock = INT64_MIN;

  /* now is the UTC time of the transaction, or NULL for no transaction. */
  session_t(const char *zone, const char *now) {
    const ty_tz_t *tz = ty_tz_find(zone);
    int dterr;
    ty_dtin_extra_t x;

    REQUIRE(nullptr != tz);
    if (nullptr != now) {
      REQUIRE(0 == ty_timestamp_parse(now, TY_DATEORDER_YMD, nullptr, &clock,
                                      &dterr, &x));
      ty_set_xact_clock(&clock);
    }
    ty_set_session_zone(tz);
  }
  ~session_t() {
    ty_set_xact_clock(nullptr);
    ty_set_session_zone(nullptr);
  }
};

/* The hooks a host would write by itself, for a session in New York. */
const ty_tz_t *new_york() { return ty_tz_find("America/New_York"); }

/* EST and EDT, each a fixed offset, seconds east. */
int ny_abbrev(void *, int, const char *w, int *type, int *offset,
              const void **tz, ty_dtin_extra_t *) {
  const std::string word = w;

  *tz = nullptr;
  *type = word == "est"   ? TY_ABBREV_TZ
          : word == "edt" ? TY_ABBREV_DTZ
                          : TY_ABBREV_NONE;
  *offset = word == "est" ? -18000 : word == "edt" ? -14400 : 0;
  return 0;
}

const void *ny_zone(void *, const char *name) { return ty_tz_find(name); }

int ny_zone_fixed(void *, const void *tz, long *east) {
  return ty_tz_fixed_offset(static_cast<const ty_tz_t *>(tz), east);
}

int ny_offset(void *, const ty_tm_t *tm, const void *tz) {
  return ty_tz_offset_for_local(
      tz ? static_cast<const ty_tz_t *>(tz) : new_york(), tm, nullptr, nullptr);
}

const ty_dtzone_t kNewYork = {nullptr,       ny_abbrev, ny_zone,
                              ny_zone_fixed, ny_offset, nullptr};

/* The UTC text of a timestamptz read with the hooks, or the DTERR code. */
std::string utc_of(const char *text, const ty_dtzone_t *hooks) {
  int64_t t;
  int dterr;
  ty_dtin_extra_t x;
  ty_tm_t tm;
  int32_t fsec;
  char out[TY_DATETIME_TEXT_MAX];

  if (0 !=
      ty_timestamptz_parse(text, TY_DATEORDER_YMD, hooks, &t, &dterr, &x)) {
    return "E " + std::to_string(dterr);
  }
  REQUIRE(0 == ty_timestamp_to_tm(t, &tm, &fsec));
  ty_timestamp_format(&tm, fsec, false, 0, nullptr, -1, TY_DATES_ISO,
                      TY_DATEORDER_YMD, out);
  return out;
}

/* The zone, in seconds west, of a timetz read with the default hooks. */
int west_of(const char *text) {
  ty_timetz_t t;
  int dterr;
  ty_dtin_extra_t x;

  REQUIRE(0 == ty_timetz_parse(text, TY_DATEORDER_YMD, &ty_dtzone_default, &t,
                               &dterr, &x));
  return t.zone;
}

} // namespace

TEST_CASE("the default zone hooks agree with a host's across DST changes") {
  // Verify the default hooks read a timestamptz as the hooks a host in New
  // York would write, before, in and after each change of 2026.
  // 1. Set the session's zone to New York.
  // 2. Read each text with the two sets of hooks.
  // 3. Both give the UTC time that is known for it.
  session_t session("America/New_York", nullptr);
  const struct {
    const char *text, *utc;
  } cases[] = {
      // The clock goes from 02:00 to 03:00 on March 8.
      {"2026-03-08 01:59:59", "2026-03-08 06:59:59"},
      {"2026-03-08 02:30:00", "2026-03-08 07:30:00"}, // skipped
      {"2026-03-08 03:00:00", "2026-03-08 07:00:00"},
      // It goes from 02:00 back to 01:00 on November 1.
      {"2026-11-01 00:59:59", "2026-11-01 04:59:59"},
      {"2026-11-01 01:30:00", "2026-11-01 06:30:00"}, // twice: the second
      {"2026-11-01 01:30:00 EDT", "2026-11-01 05:30:00"},
      {"2026-11-01 01:30:00 EST", "2026-11-01 06:30:00"},
      {"2026-11-01 02:00:00", "2026-11-01 07:00:00"},
      // A zone that the text names, across its own changes.
      {"2026-03-29 00:59:59 Europe/London", "2026-03-29 00:59:59"},
      {"2026-03-29 02:00:00 Europe/London", "2026-03-29 01:00:00"},
      {"2026-07-01 12:00:00 UTC", "2026-07-01 12:00:00"},
      {"2026-07-01 12:00:00 +05:30", "2026-07-01 06:30:00"},
  };

  for (const auto &c : cases) {
    INFO(c.text);
    CHECK(c.utc == utc_of(c.text, &kNewYork));
    CHECK(c.utc == utc_of(c.text, &ty_dtzone_default));
  }
}

TEST_CASE("the default zone hooks: abbreviations, and words not known") {
  // Verify which words the default hooks know.
  // 1. "Z" is UTC, in a session of any zone.
  // 2. An abbreviation of another zone is not known, nor a zone that is not
  //    in the database, which is its own code.
  // 3. MSK had more than one offset in Moscow: the date chooses.
  {
    session_t session("America/New_York", nullptr);
    CHECK("2026-07-01 12:00:00" ==
          utc_of("2026-07-01T12:00:00Z", &ty_dtzone_default));
    CHECK("E -1" == utc_of("2026-07-01 12:00:00 MSK", &ty_dtzone_default));
    CHECK("E -6" ==
          utc_of("2026-07-01 12:00:00 Nowhere/Land", &ty_dtzone_default));
  }
  session_t session("Europe/Moscow", nullptr);
  CHECK("2010-01-01 09:00:00" ==
        utc_of("2010-01-01 12:00:00 MSK", &ty_dtzone_default));
  CHECK("2012-01-01 08:00:00" ==
        utc_of("2012-01-01 12:00:00 MSK", &ty_dtzone_default));
}

TEST_CASE("the default zone hooks: a time with no date, and no session") {
  // Verify the offset of a time of day is that of the transaction's date.
  // 1. In January and in July, a time in New York has its own offset.
  // 2. With no transaction time, a zone of one offset has that, and another
  //    is UTC.
  // 3. With no session zone, a text with no zone is UTC.
  {
    session_t session("America/New_York", "2026-01-15 12:00:00");
    CHECK(18000 == west_of("04:05"));
  }
  {
    session_t session("America/New_York", "2026-07-15 12:00:00");
    CHECK(14400 == west_of("04:05"));
  }
  {
    session_t session("Etc/GMT-2", nullptr);
    CHECK(-7200 == west_of("04:05"));
  }
  {
    session_t session("America/New_York", nullptr);
    CHECK(0 == west_of("04:05"));
  }
  CHECK(0 == west_of("04:05"));
  CHECK("2026-07-01 12:00:00" ==
        utc_of("2026-07-01 12:00:00", &ty_dtzone_default));
}
