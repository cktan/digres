# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a READ COMMITTED statement reads, updates and deletes a row
# whose long value, out of line, another session committed after the
# statement or its transaction began (dg issue 121).
# 1. For a row store table, one with an index on the value, and a column
#    store table, and for each statement of B: load two rows.
# 2. A, in a transaction, gives row 2 a value of 64,000 bytes. B's
#    statement waits. A commits. B prints its row, and row 2 is as B left
#    it.
# 3. Again, but B has begun before A's update, and waits for nothing.
# 4. For a row store and a column store table: B's SELECT ... FOR KEY SHARE
#    has read the row, and waits for advisory lock 1231 before it locks it.
#    A gives the row a long value. B locks the row, and waits for lock 1232
#    before it reads the value. Another update, which KEY SHARE does not
#    stop, replaces it. B reads A's value (dg issue 123).
# Sourced by server.sh, using its server, held and background sessions.

tl_long="(select string_agg(md5(g::text), '') from generate_series(1, 2000) g)"
tl_case() {
  local setup=$1 stmt=$2 want=$3 left=$4 how
  for how in waits began; do
    local_psql -q -v ON_ERROR_STOP=1 > "$work/tl.log" 2>&1 <<EOF ||
drop table if exists tl;
$setup;
insert into tl values (1, 1, 'one'), (2, 2, 'two');
EOF
      fail "toast, newest: setup: $(tail -1 "$work/tl.log")"
    if [ $how = waits ]; then
      held_start tl_a
      held_send tl_a "begin; update tl set b = $tl_long where id = 2;
        select 'written';"
      held_wait tl_a written || fail "toast, newest: A's update"
      bg_start tl_b -q -c "$stmt"
      bg_waiting tl_b || fail "toast, newest: no wait: $stmt"
      held_send tl_a "commit;"
      bg_end tl_b || fail "toast, newest: $setup: $stmt"
      got=$(cat "$work/tl_b.out")
    else
      held_start tl_a
      held_send tl_a "begin; select 'begun';"
      held_wait tl_a begun || fail "toast, newest: B's begin"
      local_psql -q -c "update tl set b = $tl_long where id = 2" ||
        fail "toast, newest: A's update"
      held_send tl_a "$stmt; commit; select 'ended';"
      held_wait tl_a ended || fail "toast, newest: $setup: $stmt"
      # The rows alone, without the command tags.
      got=$(grep -Ev '^(begun|ended|BEGIN|COMMIT|(DELETE|UPDATE|INSERT) .*)$' \
        "$work/tl_a.out")
    fi
    held_end tl_a
    rm -f "$work/tl_a.in"
    [ "$got" = "$want" ] ||
      fail "toast, newest: $setup: $stmt, B $how: got '$got'"
    got=$(local_psql -c 'select a, length(b) from tl where id = 2')
    [ "$got" = "$left" ] ||
      fail "toast, newest: $setup: $stmt, B $how: left '$got'"
  done
}
tl_table='create table tl (id int primary key, a int, b text)'
for tl_setup in "$tl_table" "$tl_table; create index on tl (left(b, 10))" \
  'create table tl (id int, a int, b text) with (storage = columnar)'; do
  tl_case "$tl_setup" 'delete from tl where id = 2 returning id, length(b)' \
    '2|64000' ''
  tl_case "$tl_setup" "update tl set b = 'y' where id = 2 returning a, b" \
    '2|y' '2|1'
  tl_case "$tl_setup" \
    "update tl set b = b || 'z' where id = 2 returning length(b)" \
    '64001' '2|64001'
  tl_case "$tl_setup" 'select length(b) from tl where id = 2 for update' \
    '64000' '2|64000'
done
# ON CONFLICT has the row by its lock alone: it needs a unique key.
tl_case "$tl_table" "insert into tl values (2, 5, 'q') on conflict (id)
    do update set b = 'q' returning a, b" '2|q' '2|1'
# Wait, ten seconds at most, until the session whose pid is in tl_b.out waits
# for the held session $1.
tl_blocked_by() {
  local by of
  by=$(sed -n 's/^pid //p' "$work/$1.out")
  for _ in $(seq 100); do
    of=$(sed -n 's/^pid //p' "$work/tl_b.out")
    [ -n "$of" ] &&
      [ "$(local_psql -c "select pg_blocking_pids($of)")" = "{$by}" ] &&
      return 0
    sleep 0.1
  done
  return 1
}
for tl_with in '' 'with (storage = columnar)'; do
  local_psql -q -v ON_ERROR_STOP=1 > "$work/tl.log" 2>&1 <<EOF ||
drop table tl;
create table tl (id int, b text) $tl_with;
insert into tl values (2, 'two');
EOF
    fail "toast, key share: setup: $(tail -1 "$work/tl.log")"
  for i in 1 2; do
    held_start tl_h$i
    held_send tl_h$i "select 'pid ' || pg_backend_pid();
      select pg_advisory_lock(123$i); select 'held';"
    held_wait tl_h$i held || fail "toast, key share: advisory lock 123$i"
  done
  bg_start tl_b -q -c "select 'pid ' || pg_backend_pid()" -c "
    select id, b = $tl_long from (
      select id, b, pg_advisory_lock(1232) from (
        select id, b from tl where pg_advisory_lock(1231) is not null
          for key share offset 0) k offset 0) l"
  tl_blocked_by tl_h1 || fail "toast, key share: B has not read the row"
  local_psql -q -c "update tl set b = $tl_long" ||
    fail "toast, key share: A's update"
  # Told to end: B's psql holds the other end of its pipe open too.
  held_send tl_h1 '\q'
  held_end tl_h1
  tl_blocked_by tl_h2 || fail "toast, key share: B has not locked the row"
  local_psql -q -c "set statement_timeout = '10s'" \
    -c "update tl set b = 'new' || $tl_long" ||
    fail "toast, key share: the second update"
  held_send tl_h2 '\q'
  held_end tl_h2
  bg_end tl_b || fail "toast, key share: B: $(tail -1 "$work/tl_b.out")"
  got=$(tail -1 "$work/tl_b.out")
  [ "$got" = '2|t' ] || fail "toast, key share: $tl_with: got '$got'"
  rm -f "$work/tl_h1.in" "$work/tl_h2.in"
done
local_psql -q -c 'drop table tl' || fail "toast, newest: the drop"
