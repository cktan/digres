# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that GRANT and REVOKE ... ON ALL ... IN SCHEMA reach each object of
# the schema, and no other (../ISSUE.md, dg issue 141).
# 1. Make a schema with two tables, an index, a view and a sequence, a second
#    one with a table and a sequence, and a role that may use both.
# 2. Grant SELECT on all tables of the first: the role reads its tables and
#    its view, and not its sequence, nor the second schema's table, nor a
#    table made later.
# 3. Grant USAGE on all sequences of both schemas, in one statement.
# 4. Grant and revoke on all functions, procedures and routines of a schema
#    that has none: nothing to do. pg_catalog has functions, whose
#    privileges are not supported.
# 5. A schema that does not exist is an error. A role that owns no table of
#    the schema may not grant on them.
# 6. Revoke the SELECT from the tables of the first: the role reads none.
# 7. A transaction grants on all tables, and another drops one of them and
#    commits first: the grant does not commit, and leaves no entry behind, so
#    the role can be dropped.
# Sourced by server.sh, using its server and held-session helpers.
local_psql -v ON_ERROR_STOP=1 -c "create role ga_r" -c "create role ga_other" \
  -c "create schema ga_1" -c "create schema ga_2" \
  -c "grant usage on schema ga_1, ga_2 to ga_r, ga_other" \
  -c "create table ga_1.a (i int primary key)" -c "create table ga_1.b (i int)" \
  -c "create view ga_1.v as select 1 as i" -c "create sequence ga_1.s" \
  -c "create table ga_2.a (i int)" -c "create sequence ga_2.s" \
  > "$work/ga.log" 2>&1 || fail "grant on all: setup"

# ga_run WANT STMT...: the statements' last line is WANT.
ga_run() {
  local want=$1 got stmt args=()
  shift
  for stmt in "$@"; do args+=(-c "$stmt"); done
  got=$(local_psql -v ON_ERROR_STOP=1 "${args[@]}" 2>&1 | tail -n 1)
  echo "$*: $got" >> "$work/ga.log"
  [ "$got" = "$want" ] || fail "grant on all: $*: $got"
}

# ga_may WANT: what ga_r may SELECT, and the sequences it may use.
ga_may() {
  ga_run "$1" "select coalesce(string_agg(x, ' ' order by x), 'none') from (
    select n.nspname || '.' || c.relname || ':' || p from pg_class c
      join pg_namespace n on n.oid = c.relnamespace,
      (values ('SELECT'), ('USAGE')) v(p)
      where n.nspname like 'ga\__' and c.relkind in ('r', 'v', 'S')
        and case when p = 'USAGE'
          then c.relkind = 'S' and has_sequence_privilege('ga_r', c.oid, p)
          else has_table_privilege('ga_r', c.oid, p) end) t(x)"
}

ga_may none
ga_run GRANT 'grant select on all tables in schema ga_1 to ga_r'
ga_run 'CREATE TABLE' 'create table ga_1.later (i int)'
ga_may 'ga_1.a:SELECT ga_1.b:SELECT ga_1.v:SELECT'
ga_run 0 'set role ga_r' 'select count(*) from ga_1.a'
ga_run GRANT 'grant usage on all sequences in schema ga_1, ga_2 to ga_r'
seqs='ga_1.s:USAGE'
ga_may "ga_1.a:SELECT ga_1.b:SELECT $seqs ga_1.v:SELECT ga_2.s:USAGE"
for what in functions procedures routines; do
  ga_run GRANT "grant execute on all $what in schema ga_1 to ga_r"
  ga_run REVOKE "revoke all on all $what in schema ga_1 from public"
done
ga_run 'ERROR:  privileges on functions are not supported yet' \
  'grant execute on all functions in schema pg_catalog to ga_r'
ga_run 'ERROR:  schema "ga_none" does not exist' \
  'grant select on all tables in schema ga_none to ga_r'
ga_run 'ERROR:  permission denied for table a' 'set role ga_other' \
  'grant select on all tables in schema ga_2 to ga_r'
ga_run REVOKE 'revoke select on all tables in schema ga_1 from ga_r'
ga_may "$seqs ga_2.s:USAGE"
ga_run REVOKE 'revoke usage on all sequences in schema ga_1, ga_2 from ga_r'
ga_may none

held_start ga_a
held_send ga_a "begin; grant select on all tables in schema ga_1 to ga_r; select 'granted';"
held_wait ga_a granted || fail "grant on all: the grant"
ga_run 'DROP TABLE' "set statement_timeout = '5s'" 'drop table ga_1.b'
held_send ga_a "commit; select 'ended';"
held_wait ga_a ended || fail "grant on all: the grant's commit"
grep -q 'could not serialize access' "$work/ga_a.out" ||
  fail "grant on all: a grant on a dropped table committed"
held_end ga_a
ga_may none
ga_run 'DROP ROLE' 'revoke usage on schema ga_1, ga_2 from ga_r, ga_other' \
  'drop role ga_other' 'drop role ga_r'
ga_run 'DROP SCHEMA' 'drop schema ga_1 cascade' 'drop schema ga_2 cascade'
