# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that the zones of POSIX specs that sessions name do not fill the
# server's memory (../ISSUE.md, issue 1.60).
# 1. Name 990 specs, and one of them again: each is a zone.
# 2. Name 5,000 more in one statement: it fails at the limit.
# 3. In a new session, a new spec and an offset not of quarter hours are
#    refused, by SET, AT TIME ZONE and a timestamp's text, and the error says
#    why; a name that is no zone has no such detail.
# 4. A spec named before, a zone of the database, and an offset of quarter
#    hours are zones.
# 5. A zone's abbreviation is one: an offset of quarter hours, and another,
#    New York's mean time, which is refused and once ended the server
#    (../ISSUE.md, issue 1.79).
# Sourced by server.sh, using its server, and last: the zones stay.

# tz_is WHAT WANT SQL...: the last line that the statements print is WANT.
tz_is() {
  local what=$1 want=$2 got args=()
  shift 2
  for sql in "$@"; do
    args+=(-c "$sql")
  done
  got=$(local_psql "${args[@]}" 2>&1 | tail -n 1)
  echo "$what: $got" >> "$work/tz_limit.log"
  [ "$got" = "$want" ] || fail "time zone limit: $what: $got"
}

specs() {
  echo "select count(timestamp '2024-01-01' at time zone ('<L' || g || '>5'))
    from generate_series($1, $2) g"
}

tz_is "990 specs" 990 "$(specs 1 990)"
tz_is "the same specs" 990 "$(specs 1 990)"

full='DETAIL:  The server has the most time zones it keeps that are not in the time zone database.'
# tz_no WHAT WANT SQL...: the statements end with the error WANT, a pattern.
tz_no() {
  local what=$1 want=$2 got args=()
  shift 2
  for sql in "$@"; do
    args+=(-c "$sql")
  done
  got=$(local_psql "${args[@]}" 2>&1 | grep '^ERROR\|^DETAIL' | paste -s -d' ')
  echo "$what: $got" >> "$work/tz_limit.log"
  [[ $got == $want ]] || fail "time zone limit: $what: $got"
}

tz_no "5,000 more" "ERROR:  time zone \"<L10*>5\" not recognized $full" \
  "$(specs 1001 6000)"
tz_no "SET, a new spec" \
  "ERROR:  invalid value for parameter \"TimeZone\": \"<NEW>7\" $full" \
  "set timezone = '<NEW>7'"
tz_no "SET, a new offset" \
  "ERROR:  invalid value for parameter \"TimeZone\": \"3.4567\" $full" \
  'set time zone 3.4567'
tz_no "SET, an offset out of range" \
  'ERROR:  invalid value for parameter "TimeZone": "999" DETAIL:  UTC timezone offset is out of range.' \
  'set time zone 999'
tz_no "a text, a new spec" "ERROR:  time zone \"new7\" not recognized $full" \
  "select '2024-01-01 12:00 NEW7'::timestamptz"
tz_no "no zone" 'ERROR:  time zone "Nowhere/Land" not recognized' \
  "select timestamp '2024-01-01' at time zone 'Nowhere/Land'"
tz_is "a spec named before" '<L7>5' "set timezone = '<L7>5'" 'show timezone'
tz_is "a zone of the database" Pacific/Kiritimati \
  "set timezone = 'Pacific/Kiritimati'" 'show timezone'
tz_is "an offset of hours" '<-07>+07' 'set time zone -7' 'show timezone'
tz_is "an offset of quarter hours" '<+05:45>-05:45' 'set time zone 5.75' \
  'show timezone'
tz_is "an abbreviation" '2024-01-01 05:00:00+00' "set timezone = 'UTC'" \
  "select date_trunc('day', timestamptz '2024-01-01 12:00+00', 'EST')"
tz_no "an abbreviation of another offset" \
  "ERROR:  time zone \"LMT\" not recognized $full" \
  "set timezone = 'America/New_York'" \
  "select date_trunc('day', timestamptz '2024-01-01 12:00+00', 'LMT')"
tz_is "the server is up" 1 'select 1'
