# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a RENAME or a DROP is refused before it waits for a lock, if
# its role may not do it, or its name is of another kind (../ISSUE.md, dg
# issue 127).
# 1. Make a table, a view on it, and a schema with a table. One role owns
#    nothing, and another the schema.
# 2. A session reads the three in a transaction, and holds it open.
# 3. The role that owns nothing is refused each RENAME and DROP by its
#    privilege, or by the kind of the name, and by no timeout.
# 4. The session ends. The schema's owner drops the table in it, which
#    another role owns, as PostgreSQL allows.
# Sourced by server.sh, using its server and held sessions.

local_psql -v ON_ERROR_STOP=1 \
  -c 'create table of_t (a int, constraint of_c check (a > 0))' \
  -c 'create view of_v as select a from of_t' \
  -c 'create role of_none' -c 'create role of_schema' \
  -c 'create schema of_s authorization of_schema' \
  -c 'create table of_s.t (a int)' > "$work/of.log" 2>&1 ||
  fail "owner first: setup"
held_start of_a
held_send of_a "begin; select a from of_t; select a from of_v;
  select a from of_s.t; select 'reads';"
held_wait of_a reads || fail "owner first: the reader"
while IFS='|' read -r stmt want; do
  got=$(local_psql -c 'set role of_none' -c "set statement_timeout = '5s'" \
    -c "$stmt" 2>&1 | grep '^ERROR')
  echo "$stmt: $got" >> "$work/of.log"
  [ "$got" = "ERROR:  $want" ] || fail "owner first: $stmt: $got"
done << 'OUT'
alter table of_t rename to of_x|must be owner of table of_t
alter table of_t rename column a to b|must be owner of table of_t
alter table of_t rename constraint of_c to of_d|must be owner of table of_t
alter view of_v rename to of_x|must be owner of view of_v
alter view of_v rename column a to b|must be owner of view of_v
drop table of_t|must be owner of table of_t
drop table of_nosuch, of_t|table "of_nosuch" does not exist
drop table if exists of_nosuch, of_t|must be owner of table of_t
drop table of_v|"of_v" is not a table
drop view of_v|must be owner of view of_v
drop view of_t|"of_t" is not a view
OUT
held_end of_a
got=$(local_psql -c 'set role of_schema' -c 'drop table of_s.t' 2>&1 |
  tail -n 1)
[ "$got" = 'DROP TABLE' ] || fail "owner first: the schema's owner: $got"
local_psql -c 'drop view of_v' -c 'drop table of_t' -c 'drop schema of_s' \
  -c 'drop role of_none, of_schema' >> "$work/of.log" 2>&1
