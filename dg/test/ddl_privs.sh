# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a foreign key and ALTER SEQUENCE ... OWNED BY ask for the
# privileges that PostgreSQL asks for (../ISSUE.md, dg issue 128).
# 1. Make a table and a sequence, a table that a role may refer to, and one
#    that another role owns. The first role owns a table of its own.
# 2. A session reads the first table, and holds its transaction open.
# 3. The role is refused each foreign key to that table at once, by its
#    privilege and by no timeout, and each OWNED BY of what is not its own.
# 4. The role refers to the table it may refer to, to a table of its own,
#    and to the new table itself; and gives its table its own sequence.
# 5. The superuser adds a serial and an identity column to the other role's
#    table: their sequences are that role's, which draws from them, and
#    drops the table with them.
# 6. The superuser may not link a sequence and a table of two owners.
# Sourced by server.sh, using its server and held sessions.

local_psql -v ON_ERROR_STOP=1 \
  -c 'create role pr_none' -c 'create role pr_other' \
  -c 'grant create, usage on schema public to pr_none' \
  -c 'create table pr_t (a int primary key)' \
  -c 'create table pr_may (a int primary key)' \
  -c 'grant references on pr_may to pr_none' \
  -c 'create sequence pr_s' \
  -c 'create table pr_o (a int)' -c 'alter table pr_o owner to pr_other' \
  -c 'set role pr_none' -c 'create table pr_mine (a int primary key)' \
  -c 'create sequence pr_ms' > "$work/pr.log" 2>&1 ||
  fail "ddl privileges: setup"

# pr_as ROLE WANT STMT...: ROLE's statements end with WANT, their last line.
pr_as() {
  local role=$1 want=$2 got stmt args=()
  shift 2
  for stmt in "$@"; do args+=(-c "$stmt"); done
  got=$(local_psql -v ON_ERROR_STOP=1 -c "set role $role" \
    -c "set statement_timeout = '5s'" "${args[@]}" 2>&1 |
    grep -v '^DETAIL\|^HINT\|^LINE\|^ ' | tail -n 1)
  echo "$role: $*: $got" >> "$work/pr.log"
  [ "$got" = "$want" ] || fail "ddl privileges: $role: $*: $got"
}

held_start pr_a
held_send pr_a "begin; select a from pr_t; select 'reads';"
held_wait pr_a reads || fail "ddl privileges: the reader"
no="ERROR:  permission denied for table pr_t"
pr_as pr_none "$no" 'create table pr_x (a int references pr_t)'
pr_as pr_none "$no" 'create table pr_x (a int, foreign key (a) references pr_t (a))'
pr_as pr_none "$no" 'alter table pr_mine add foreign key (a) references pr_t'
held_end pr_a
no="ERROR:  must be owner of sequence pr_s"
pr_as pr_none "$no" 'alter sequence pr_s owned by pr_mine.a'
pr_as pr_none "$no" 'alter sequence pr_s owned by none'
two="ERROR:  sequence must have same owner as table it is linked to"
pr_as pr_none "$two" 'alter sequence pr_ms owned by pr_t.a'
pr_as pr_none 'DROP TABLE' 'create table pr_x (a int references pr_may)' \
  'drop table pr_x'
pr_as pr_none 'DROP TABLE' 'create table pr_x (a int references pr_mine)' \
  'drop table pr_x'
pr_as pr_none 'DROP TABLE' \
  'create table pr_x (a int primary key, b int references pr_x)' \
  'drop table pr_x'
pr_as pr_none 'ALTER SEQUENCE' 'alter sequence pr_ms owned by pr_mine.a'
pr_as none 'ALTER TABLE' 'alter table pr_o add column s serial' \
  'alter table pr_o add column i int generated always as identity'
pr_as pr_other 'INSERT 0 1' 'insert into pr_o (a) values (1)'
pr_as none "$two" 'alter sequence pr_s owned by pr_o.a'
pr_as pr_other 'DROP TABLE' 'drop table pr_o'
pr_as none 'DROP ROLE' 'drop table pr_mine, pr_may, pr_t' \
  'drop sequence pr_s' 'revoke all on schema public from pr_none' \
  'drop role pr_none, pr_other'
