# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that DROP OWNED BY removes the entries of pg_global that name the
# role and whose object is gone (../ISSUE.md, dg issue 142). DROP ROLE, in
# another database, counts the entries that name the role.
# 1. Make a role, and a database to count from. A privilege on the database
#    keeps the role from being dropped by a count.
# 2. Leave two entries of sequences that are gone: one the role owned, one
#    it had a privilege on. A REPEATABLE READ transaction drops a table that
#    was given the sequence after its snapshot; sm drops the sequence after
#    the commit, and its entry stays.
# 3. DROP OWNED BY another role, or in the other database, leaves both, and
#    so does one that is rolled back.
# 4. REASSIGN OWNED BY, and then DROP OWNED BY, remove both. A table the
#    role had has its new owner still.
# 5. The role can be dropped from the other database.
# Sourced by server.sh, using its server and held-session helpers.
local_psql -v ON_ERROR_STOP=1 -c 'create role oe_r' -c 'create role oe_other' \
  -c 'create database oe_db' -c 'create table oe_keep (a int)' \
  -c 'alter table oe_keep owner to oe_r' \
  > "$work/oe.log" 2>&1 || fail "dead entry: setup"

# oe_do DB STMT...: each statement succeeds in the database DB.
oe_do() {
  local db=$1 stmt args=()
  shift
  for stmt in "$@"; do args+=(-c "$stmt"); done
  psql -X -A -t -h "$work" -p "$port" -d "$db" -v ON_ERROR_STOP=1 \
    "${args[@]}" >> "$work/oe.log" 2>&1 || fail "dead entry: $*"
}

# oe_left WANT WHAT: the entries of this database that name oe_r after WHAT,
# as a DROP ROLE that is refused in oe_db counts them.
oe_left() {
  local out got
  oe_do oe_db 'grant connect on database oe_db to oe_r'
  out=$(psql -X -A -t -h "$work" -p "$port" -d oe_db -c 'drop role oe_r' 2>&1)
  echo "$2: $out" >> "$work/oe.log"
  grep -q 'privileges for database oe_db$' <<< "$out" ||
    fail "dead entry: $2: DROP ROLE: $out"
  got=$(sed -n 's/^\(DETAIL:  \)\{0,1\}\([0-9]*\) objects\{0,1\} in database postgres$/\2/p' \
    <<< "$out")
  [ "${got:-0}" = "$1" ] || fail "dead entry: $2: ${got:-0} entries, not $1"
}

# oe_orphan N STMT...: leave the entry of a sequence oe_qN that is gone, made
# by STMTs before the drop of the table oe_tN that is given it.
oe_orphan() {
  local n=$1
  shift
  oe_do postgres "create table oe_t$n (a int)" "create sequence oe_q$n" "$@"
  held_start "oe_a$n"
  held_send "oe_a$n" "begin isolation level repeatable read; select count(*) from oe_t$n; select 'begun';"
  held_wait "oe_a$n" begun || fail "dead entry: snapshot $n"
  oe_do postgres "alter sequence oe_q$n owned by oe_t$n.a"
  held_send "oe_a$n" "drop table oe_t$n; commit; select 'ended';"
  held_wait "oe_a$n" ended || fail "dead entry: drop $n"
  held_end "oe_a$n"
  [ "$(local_psql -c "select count(*) from pg_class
    where relname in ('oe_t$n', 'oe_q$n')" 2>&1)" = 0 ] ||
    fail "dead entry: table or sequence $n is still there"
}

oe_orphan 1 'alter table oe_t1 owner to oe_r' 'alter sequence oe_q1 owner to oe_r'
oe_left 2 'a dead entry of an owner, and a table'
oe_orphan 2 'grant usage on sequence oe_q2 to oe_r'
oe_left 3 'a dead entry of a privilege too'

oe_do postgres 'drop owned by oe_other'
oe_left 3 'DROP OWNED of another role'
oe_do oe_db 'drop owned by oe_r'
oe_left 3 'DROP OWNED in another database'
oe_do postgres 'begin' 'drop owned by oe_r' 'rollback'
oe_left 3 'a DROP OWNED rolled back'
oe_do postgres 'reassign owned by oe_r to oe_other' 'drop owned by oe_r'
oe_left 0 'REASSIGN OWNED and DROP OWNED'
[ "$(local_psql -c "select pg_get_userbyid(relowner) from pg_class
  where relname = 'oe_keep'" 2>&1)" = oe_other ] ||
  fail "dead entry: the live table's owner"

oe_do oe_db 'revoke connect on database oe_db from oe_r' 'drop role oe_r'
oe_do postgres 'drop table oe_keep' 'drop role oe_other' 'drop database oe_db'

# Verify that a rolled-back DROP OWNED keeps the role memberships it
# deleted (../ISSUE.md 1.112).
# 1. dos_b is a member of dos_c, granted by dos_a.
# 2. Roll the drop back to a savepoint, then by an outer savepoint after
#    an inner one is released.
# 3. The membership is still there; a drop that commits removes it.
oe_do postgres 'create role dos_a' 'create role dos_b' 'create role dos_c' \
  'grant dos_c to dos_a with admin true' \
  'grant dos_c to dos_b granted by dos_a'

# dos_left WANT WHAT: the members of dos_c after WHAT.
dos_left() {
  local got
  got=$(local_psql -c "select string_agg(member::regrole::text, ','
    order by member::regrole::text) from pg_auth_members
    where roleid = 'dos_c'::regrole" 2>&1)
  [ "$got" = "$1" ] || fail "savepoint: $2: members $got, not $1"
}

oe_do postgres 'begin' 'savepoint s' 'drop owned by dos_a' 'rollback to s' \
  'commit'
dos_left dos_a,dos_b 'a DROP OWNED rolled back to a savepoint'
oe_do postgres 'begin' 'savepoint o' 'savepoint i' 'drop owned by dos_a' \
  'release i' 'rollback to o' 'commit'
dos_left dos_a,dos_b 'a released DROP OWNED, rolled back outside'
oe_do postgres 'begin' 'savepoint s' 'drop owned by dos_a' 'release s' 'commit'
dos_left dos_a 'a committed DROP OWNED'
oe_do postgres 'drop role dos_b' 'drop role dos_a' 'drop role dos_c'
