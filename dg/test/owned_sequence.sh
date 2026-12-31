# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a sequence dropped with its table or its column leaves no
# entry in pg_global (../ISSUE.md, dg issue 140). DROP ROLE, in
# another database, counts the entries that name the role.
# 1. Make a role, and a database to count from. A privilege on the database
#    keeps the role from being dropped by a count.
# 2. Drop a table with a serial and an identity column, and one that a
#    column was given a sequence of: no entry is left.
# 3. Drop a serial column, then an identity column: each one's entry goes,
#    and the table's stays.
# 4. Drop a table whose sequence the role has a privilege on.
# 5. Roll a drop back, whole and to a savepoint: every entry stays.
# 6. A sequence that was given to no column stays, with its entry.
# 7. DROP SCHEMA ... CASCADE and DROP OWNED leave none.
# 8. The role can be dropped from the other database.
# Sourced by server.sh, using its server.
local_psql -v ON_ERROR_STOP=1 -c 'create role os_r' \
  -c 'create database os_db' -c 'create schema os_s' \
  -c 'grant connect on database os_db to os_r' \
  > "$work/os.log" 2>&1 || fail "owned sequence: setup"

# os_do STMT...: each statement succeeds.
os_do() {
  local stmt args=()
  for stmt in "$@"; do args+=(-c "$stmt"); done
  local_psql -v ON_ERROR_STOP=1 "${args[@]}" >> "$work/os.log" 2>&1 ||
    fail "owned sequence: $*"
}

# os_left WANT WHAT: the entries of this database that name os_r after WHAT,
# as a DROP ROLE that is refused in os_db counts them.
os_left() {
  local out got
  out=$(psql -X -A -t -h "$work" -p "$port" -d os_db -c 'drop role os_r' 2>&1)
  echo "$2: $out" >> "$work/os.log"
  grep -q 'privileges for database os_db$' <<< "$out" ||
    fail "owned sequence: $2: DROP ROLE: $out"
  got=$(sed -n 's/^\(DETAIL:  \)\{0,1\}\([0-9]*\) objects\{0,1\} in database postgres$/\2/p' \
    <<< "$out")
  [ "${got:-0}" = "$1" ] ||
    fail "owned sequence: $2: ${got:-0} entries, not $1"
}

os_table='create table os_t (a serial, b int generated always as identity, c int)'
os_owner='alter table os_t owner to os_r'

os_do "$os_table" "$os_owner"
os_left 3 'a table and its two sequences'
os_do 'drop table os_t'
os_left 0 'DROP TABLE'
os_do 'create table os_t (c int)' 'create sequence os_q' \
  'alter sequence os_q owned by os_t.c' "$os_owner"
os_left 2 'a table given a sequence'
os_do 'drop table os_t'
os_left 0 'DROP TABLE of a table given a sequence'

os_do "$os_table" "$os_owner" 'alter table os_t drop column a'
os_left 2 'DROP COLUMN of a serial column'
os_do 'alter table os_t drop column b'
os_left 1 'DROP COLUMN of an identity column'
os_do 'drop table os_t'

os_do "$os_table" 'grant usage on sequence os_t_a_seq to os_r'
os_left 1 'a privilege on a sequence'
os_do 'drop table os_t'
os_left 0 'DROP TABLE of a sequence with a privilege'

os_do "$os_table" "$os_owner" 'begin' 'drop table os_t' 'rollback'
os_left 3 'a DROP TABLE rolled back'
os_do 'begin' 'savepoint x' 'alter table os_t drop column a' \
  'rollback to x' 'alter table os_t drop column b' 'commit'
os_left 2 'a DROP COLUMN rolled back to a savepoint, and one not'
os_do 'alter sequence os_t_a_seq owned by none' 'drop table os_t'
os_left 1 'DROP TABLE of a table whose sequence was taken from it'
os_do "select nextval('os_t_a_seq')" 'drop sequence os_t_a_seq'
os_left 0 'DROP SEQUENCE'

os_do "create table os_s.t (a serial)" 'alter table os_s.t owner to os_r' \
  'drop schema os_s cascade'
os_left 0 'DROP SCHEMA ... CASCADE'
# DROP OWNED revokes the privilege on os_db too: granted again.
os_do "$os_table" "$os_owner" 'drop owned by os_r' \
  'grant connect on database os_db to os_r'
os_left 0 'DROP OWNED'

os_do 'revoke connect on database os_db from os_r'
[ "$(psql -X -A -t -h "$work" -p "$port" -d os_db -c 'drop role os_r' 2>&1)" = \
  'DROP ROLE' ] || fail "owned sequence: DROP ROLE"
os_do 'drop database os_db'
