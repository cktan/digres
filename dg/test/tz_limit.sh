# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that the zones of POSIX specs that sessions name do not fill the
# server's memory (../ISSUE.md, issue 1.60).
# 1. Name 990 specs, and one of them again: each is a zone.
# 2. Name 5,000 more in one statement: it fails at the limit.
# 3. In a new session, a new spec and a new offset are refused; a spec
#    named before, and a zone of the database, are not.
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
got=$(local_psql -c "$(specs 1001 6000)" 2>&1 | tail -n 1)
echo "5,000 more: $got" >> "$work/tz_limit.log"
case $got in
'ERROR:  time zone "<L10'*'>5" not recognized') ;;
*) fail "time zone limit: 5,000 more: $got" ;;
esac
tz_is "a new spec" 'ERROR:  invalid value for parameter "TimeZone": "<NEW>7"' \
  "set timezone = '<NEW>7'"
tz_is "a spec named before" '<L7>5' "set timezone = '<L7>5'" 'show timezone'
tz_is "a zone of the database" Pacific/Kiritimati \
  "set timezone = 'Pacific/Kiritimati'" 'show timezone'
got=$(local_psql -c 'set time zone 3.4567' 2>&1)
echo "a new offset: $got" >> "$work/tz_limit.log"
[[ $got == ERROR:* ]] || fail "time zone limit: a new offset: $got"
