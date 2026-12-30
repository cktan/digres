# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a statement which replaces or drops a table's store runs after
# it waited for another session's TRUNCATE, which gave the table a store newer
# than its snapshot (../ISSUE.md, dg issue 116).
# 1. For each statement, make a table with an index and one row. Session A
#    truncates it, inserts a row, and does not commit.
# 2. Session B runs the statement, and waits: a TRUNCATE; a DROP TABLE; and
#    an ALTER TABLE that writes every row again.
# 3. A commits. B ends within ten seconds, with no error.
# 4. The table has what B's statement left, by its index too.
# Sourced by server.sh, using its server, held and background sessions.

# Run one case: NAME, B's statement, its tag, a query, and what it gives.
truncate_waited() {
  local name=tw_$1 got
  local_psql -c "create table $name (a int primary key, b int)" \
    -c "insert into $name values (1, 1)" > "$work/$name.log" 2>&1
  held_start "$name"
  held_send "$name" "begin; truncate $name; insert into $name values (2, 2);
    select 'truncated';"
  held_wait "$name" truncated || fail "waited for a TRUNCATE, $1: A's"
  bg_start "${name}_b" -c "${2//TABLE/$name}"
  bg_waiting "${name}_b" || fail "waited for a TRUNCATE, $1: B did not wait"
  held_send "$name" 'commit;'
  bg_end "${name}_b" || fail "waited for a TRUNCATE, $1: B did not end"
  held_end "$name"
  grep -qx "$3" "$work/${name}_b.out" ||
    fail "waited for a TRUNCATE, $1: B's answer"
  got=$(local_psql -c 'set enable_seqscan = off' -c "${4//TABLE/$name}" 2>&1 |
    grep -v '^SET$' | tr '\n' ' ')
  echo "$1: $got" >> "$work/$name.log"
  [ "$got" = "$5" ] || fail "waited for a TRUNCATE, $1: the table: $got"
}
truncate_waited truncate 'truncate TABLE' 'TRUNCATE TABLE' \
  'insert into TABLE values (2, 3) returning a, b' '2|3 INSERT 0 1 '
truncate_waited drop 'drop table TABLE' 'DROP TABLE' \
  "select count(*) from pg_class where relname = 'TABLE'" '0 '
truncate_waited rewrite \
  'alter table TABLE add column c float8 default random()' 'ALTER TABLE' \
  'select a, b, c is not null from TABLE where a = 2' '2|2|t '
