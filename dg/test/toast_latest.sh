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
local_psql -q -c 'drop table tl' || fail "toast, newest: the drop"
