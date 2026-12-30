# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that LOCK TABLE of a view locks the view, and each table and view its
# query reads, in the mode asked for (../ISSUE.md, dg issue 118).
# 1. Make a table, a second one read by a subquery alone, a view on both, and
#    a view on that view. Session A locks the outer view in SHARE mode.
# 2. Session B, with NOWAIT: a SHARE lock of each of the four is free, and a
#    ROW EXCLUSIVE lock of each is not, by the relation's own name. A lock of
#    the outer view in ROW EXCLUSIVE mode is not free either.
# 3. B's insert waits for A, and goes in once A commits.
# 4. A holds the inner table alone: B's lock of the outer view, with NOWAIT,
#    fails on that table, and B holds nothing after it.
# 5. A locks the view in a savepoint and rolls back to it, and then ends: the
#    view and the tables are free, to drop too.
# Sourced by server.sh, using its server, held and background sessions.

# B's LOCK of relation $1 in mode $2 with NOWAIT: "free", or the error.
lock_state() {
  local out
  out=$(local_psql -c "begin; lock table $1 in $2 mode nowait; commit" 2>&1)
  case $out in
    *ERROR:*) sed -n 's/^ERROR:  //p' <<< "$out" ;;
    *) echo free ;;
  esac
}
local_psql -v ON_ERROR_STOP=1 \
  -c 'create table lv_t (a int primary key); create table lv_u (a int)' \
  -c 'create view lv_in as
        select a from lv_t where a not in (select a from lv_u)' \
  -c 'create view lv_out as select a from lv_in' > "$work/lv.log" 2>&1 ||
  fail "lock of a view: setup"
held_start lv_a
held_send lv_a "begin; lock table lv_out in share mode; select 'locked';"
held_wait lv_a locked || fail "lock of a view: the lock"
for rel in lv_t lv_u lv_in lv_out; do
  got=$(lock_state $rel share)
  [ "$got" = free ] || fail "lock of a view: SHARE of $rel: $got"
  got=$(lock_state $rel 'row exclusive')
  [ "$got" = "could not obtain lock on relation \"$rel\"" ] ||
    fail "lock of a view: ROW EXCLUSIVE of $rel: $got"
done
bg_start lv_b -c 'insert into lv_t values (1)'
bg_waiting lv_b || fail "lock of a view: an insert did not wait"
held_send lv_a "commit; begin; lock table lv_u; select 'inner';"
bg_end lv_b || fail "lock of a view: an insert after the commit"
held_wait lv_a inner || fail "lock of a view: the inner table's lock"
got=$(lock_state lv_out share)
[ "$got" = 'could not obtain lock on relation "lv_u"' ] ||
  fail "lock of a view: with its table locked: $got"
got=$(lock_state lv_t 'access exclusive')
[ "$got" = free ] || fail "lock of a view: left by a failed one: $got"
held_send lv_a "commit; begin; savepoint s; lock table lv_out;
  rollback to s; select 'back';"
held_wait lv_a back || fail "lock of a view: in a savepoint"
held_end lv_a
[ "$(local_psql -c 'select a from lv_out')" = 1 ] ||
  fail "lock of a view: the view's row"
local_psql -v ON_ERROR_STOP=1 -c "set lock_timeout = '5s'" \
  -c 'drop table lv_t, lv_u cascade' >> "$work/lv.log" 2>&1 ||
  fail "lock of a view: the drop"
