# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a session which rolled back to a savepoint, and so holds no
# lock of a table, holds up no DROP of it, and that no DDL hangs
# (../ISSUE.md, issues 1.86 and 1.87).
# 1. For each kind of table, session A reads it inside a savepoint, rolls
#    back to the savepoint, and stays in its transaction.
# 2. Session B drops the table. It ends within five seconds.
# 3. A, in the same transaction, makes a table, and commits.
# 4. A third session makes a table.
# Sourced by server.sh, using its server, and its held and background
# sessions.

for kind in row columnar; do
  name=dsv_$kind
  local_psql -v ON_ERROR_STOP=1 \
    -c "create table $name (a int) with (storage = '$kind')" \
    -c "insert into $name select generate_series(1, 100)" \
    > "$work/$name.log" 2>&1 || fail "drop after a savepoint, $kind: setup"

  # 1.
  held_start "$name"
  held_send "$name" "begin; savepoint s; select count(*) from $name;
    rollback to s; select 'rolled back';"
  held_wait "$name" 'rolled back' ||
    fail "drop after a savepoint, $kind: the reader"

  # 2.
  SECONDS=0
  bg_start "${name}_b" -c "drop table $name"
  bg_end "${name}_b" || fail "drop after a savepoint, $kind: B did not end"
  [ "$SECONDS" -le 5 ] || fail "drop after a savepoint, $kind: B took ${SECONDS}s"
  [ "$(tail -1 "$work/${name}_b.out")" = 'DROP TABLE' ] ||
    fail "drop after a savepoint, $kind: $(cat "$work/${name}_b.out")"

  # 3.
  held_send "$name" "create table ${name}_a (a int); commit;
    select 'committed';"
  held_wait "$name" committed ||
    fail "drop after a savepoint, $kind: A did not commit"
  held_end "$name"

  # 4.
  bg_start "${name}_c" -c "create table ${name}_c (a int)" \
    -c "drop table ${name}_a, ${name}_c"
  bg_end "${name}_c" ||
    fail "drop after a savepoint, $kind: a third session did not end"
  [ "$(tail -1 "$work/${name}_c.out")" = 'DROP TABLE' ] ||
    fail "drop after a savepoint, $kind: $(cat "$work/${name}_c.out")"
done
