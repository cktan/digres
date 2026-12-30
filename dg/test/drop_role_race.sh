# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a DROP ROLE and a transaction that names the role do not
# both commit (../ISSUE.md, issue 1.71).
# 1. Make a table, and a role for each case.
# 2. A session grants the table, the schema public or the database to a
#    role, gives it a table, or makes a table as it, and does not commit.
# 3. DROP ROLE of that role succeeds at once.
# 4. The session's COMMIT fails, and nothing names the role.
# Sourced by server.sh, using its server and held sessions.

local_psql -v ON_ERROR_STOP=1 -c 'create table dp_t (a int)' \
  -c 'create role dp_maker' \
  -c 'grant create on schema public to dp_maker' \
  > "$work/dp.log" 2>&1 || fail "drop role race: setup"

# dp_case ROLE STMT: STMT names ROLE in a transaction that is open while
# ROLE is dropped.
dp_case() {
  local role=$1 stmt=$2 got
  [ "$role" = dp_maker ] ||
    local_psql -c "create role $role" >> "$work/dp.log" 2>&1
  held_start "s_$role"
  held_send "s_$role" "begin; $stmt; select 'done';"
  held_wait "s_$role" done || fail "drop role race: $role: the first session"
  if [ "$role" = dp_maker ]; then
    local_psql -c 'revoke create on schema public from dp_maker' \
      >> "$work/dp.log" 2>&1
  fi
  got=$(local_psql -c "set statement_timeout = '5s'" \
    -c "drop role $role" 2>&1 | tail -n 1)
  [ "$got" = 'DROP ROLE' ] || fail "drop role race: $role: DROP ROLE: $got"
  held_send "s_$role" "commit;"
  held_end "s_$role"
  grep -q '^DETAIL:  Another session dropped a role' "$work/s_$role.out" ||
    fail "drop role race: $role: $(cat "$work/s_$role.out")"
}

dp_case dp_grant 'grant select on dp_t to dp_grant'
dp_case dp_schema 'grant usage on schema public to dp_schema'
dp_case dp_db 'grant connect on database postgres to dp_db'
dp_case dp_owner 'create table dp_o (a int); alter table dp_o owner to dp_owner'
dp_case dp_maker 'set role dp_maker; create table dp_m (a int)'

got=$(local_psql -c "select count(*) from pg_class
  where relname in ('dp_o', 'dp_m')" 2>&1)
[ "$got" = 0 ] || fail "drop role race: a failed COMMIT left a table: $got"
local_psql -v ON_ERROR_STOP=1 -c 'drop table dp_t' >> "$work/dp.log" 2>&1 ||
  fail "drop role race: cleanup"
