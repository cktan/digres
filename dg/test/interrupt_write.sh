# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that an interrupt which ends no statement leaves a write that waits
# for another transaction whole, and done once: the write has put its row, or
# a key of it, in before it waits (../ISSUE.md 1.41).
# 1. For each case, make a table with a unique column u. Session A writes
#    u = 5 and does not commit.
# 2. Session B checks its client's connection every 5 ms, each check an
#    interrupt, and writes u = 5: an insert into a table with no key, and one
#    with a key; an update; and INSERT ... ON CONFLICT, which A's key a = 1
#    makes wait after u is in. It waits, for half a second at least.
# 3. A aborts, or commits. B ends within ten seconds, and commits.
# 4. The table's rows, and its rows by the index of u, are B's one row, or
#    A's; and the index holds no key of a row not there: u = 5 goes in.
# 5. A lock_timeout ends B's wait, although checks come more often than it
#    is long; and so does a cancel.
# 6. A client that is gone ends its session's wait: kill B's psql, and its
#    backend no longer waits within ten seconds, while A holds the row.
# Sourced by server.sh, using its server, held and background sessions.

# Run one case: NAME, the table's columns, its first rows, A's write, how A
# ends, B's write, and the rows and B's tag expected.
interrupted_write() {
  local name=iw_$1 got
  local_psql -c "create table $name ($2)" > "$work/$name.log" 2>&1
  [ -z "$3" ] ||
    local_psql -c "insert into $name values $3" >> "$work/$name.log" 2>&1
  held_start "$name"
  held_send "$name" "begin; insert into $name values $4; select 'written';"
  held_wait "$name" written || fail "interrupted write $1: A's row"
  bg_start "${name}_b" -c "set client_connection_check_interval = '5ms'" \
    -c "${6//TABLE/$name}"
  bg_waiting "${name}_b" || fail "interrupted write $1: B did not wait"
  held_send "$name" "$5;"
  bg_end "${name}_b" || fail "interrupted write $1: B did not end"
  held_end "$name"
  grep -qx "$8" "$work/${name}_b.out" ||
    fail "interrupted write $1: B's answer"
  got=$(local_psql -c "select a, u from $name order by a, u" \
    -c 'set enable_seqscan = off' \
    -c "select 'by u', a, u from $name where u = 5" 2>&1 |
    grep -v '^SET$' | tr '\n' ' ')
  echo "$1: $got" >> "$work/$name.log"
  [ "$got" = "$7" ] || fail "interrupted write $1: the rows: $got"
}
keyed='a int primary key, u int unique'
interrupted_write keyless 'a int, u int unique' '' '(1, 5)' rollback \
  'insert into TABLE values (2, 5)' '2|5 by u|2|5 ' 'INSERT 0 1'
interrupted_write insert "$keyed" '' '(1, 5)' rollback \
  'insert into TABLE values (2, 5)' '2|5 by u|2|5 ' 'INSERT 0 1'
interrupted_write update "$keyed" '(1, 1)' '(2, 5)' rollback \
  'update TABLE set u = 5 where a = 1' '1|5 by u|1|5 ' 'UPDATE 1'
interrupted_write abort "$keyed" '' '(1, 100)' rollback \
  'insert into TABLE values (1, 5) on conflict do nothing' \
  '1|5 by u|1|5 ' 'INSERT 0 1'
interrupted_write commit "$keyed" '' '(1, 100)' commit \
  'insert into TABLE values (1, 5) on conflict do nothing' \
  '1|100 ' 'INSERT 0 0'
[ "$(local_psql -c 'insert into iw_commit values (7, 5)' 2>&1)" = 'INSERT 0 1' ] ||
  fail "interrupted write: a key left by a conflict"

# 5. A lock_timeout, and a cancel.
held_start iw_a
held_send iw_a "begin; update iw_insert set a = 3 where a = 2; select 'held';"
held_wait iw_a held || fail "interrupted write: the row held"
local_psql -c "set client_connection_check_interval = '5ms'" \
  -c "set lock_timeout = '300ms'" -c 'delete from iw_insert' \
  > "$work/iw_timeout.out" 2>&1
grep -q 'canceling statement due to lock timeout' "$work/iw_timeout.out" ||
  fail "interrupted write: lock_timeout"
bg_start iw_cancel -c "select 'pid ' || pg_backend_pid()" \
  -c "set client_connection_check_interval = '5ms'" -c 'delete from iw_insert'
bg_waiting iw_cancel || fail "interrupted write: the cancelled did not wait"
pid=$(sed -n 's/^pid //p' "$work/iw_cancel.out")
local_psql -c "select pg_cancel_backend($pid)" > "$work/iw.out" 2>&1
bg_end iw_cancel
grep -q 'canceling statement due to user request' "$work/iw_cancel.out" ||
  fail "interrupted write: a cancel"

# 6. A client gone: psql itself, not a shell that runs it.
psql -X -A -t -h "$work" -p "$port" -d postgres \
  -c "select 'pid ' || pg_backend_pid()" \
  -c "set client_connection_check_interval = '50ms'" \
  -c 'delete from iw_insert' > "$work/iw_gone.out" 2>&1 &
gone=$!
[ "$(wait_state $gone "$work/iw_gone.out")" = waited ] ||
  fail "interrupted write: the lost did not wait"
pid=$(sed -n 's/^pid //p' "$work/iw_gone.out")
kill -KILL $gone
wait $gone 2> /dev/null
for _ in $(seq 100); do
  left=$(local_psql -c "select pg_blocking_pids($pid) <> '{}'")
  [ "$left" = f ] && break
  sleep 0.1
done
[ "$left" = f ] || fail "interrupted write: a lost client's session waits on"
held_send iw_a 'rollback;'
held_end iw_a
