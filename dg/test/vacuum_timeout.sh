# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a statement timeout fails a VACUUM of one table: digres checks
# for it after the last table too (../ISSUE.md, dg issues 113 and 146).
# 1. Make a table of 20,000 rows.
# 2. VACUUM it with a statement_timeout of 1 ms, until one fails with the
#    timeout: 100 tries at most. A try can succeed, if the VACUUM ends before
#    a busy machine fires the timer, but not each of 100.
# 3. Any other error fails the test at once.
# Sourced by server.sh, using its server, local_psql and fail.
local_psql -c 'create table vac_to (a int4 primary key, b text)' \
  -c 'insert into vac_to select i, md5(i::text) from generate_series(1, 20000) i' \
  > "$work/vac_to.out" 2>&1
for i in $(seq 100); do
  out=$(local_psql -c "set statement_timeout = '1ms'" -c 'vacuum vac_to' 2>&1)
  echo "try $i: $out" >> "$work/vac_to.out"
  grep -q 'VACUUM' <<< "$out" || break
done
grep -q 'ERROR:  canceling statement due to statement timeout' <<< "$out" ||
  fail "vacuum timeout: one table, after $i tries: $out"

# Verify that a statement timeout ends the VACUUM of a table part way, and
# not as the table ends (../ISSUE.md 7.8).
# 1. Make a table of 400,000 rows, whose VACUUM takes far longer than a
#    connection.
# 2. Time five VACUUMs, and five with a statement_timeout of 20 ms, which
#    must each fail with the timeout. The fastest of each five is compared,
#    so that a busy machine delays neither. uptime_ms() is copy_alarm.sh's:
#    a step of the wall clock does not change it.
# 3. The fastest that failed took less than half of the fastest that ended.
# 4. Every row is there.
local_psql -c 'create table vac_cut (a int4 primary key, b text)' \
  -c "insert into vac_cut select i, md5(i::text) || md5((i + 1)::text) from generate_series(1, 400000) i" \
  > "$work/vac_cut.out" 2>&1
full_ms=1000000
cut_ms=1000000
for i in 1 2 3 4 5; do
  t0=$(uptime_ms)
  local_psql -c 'vacuum vac_cut' >> "$work/vac_cut.out" 2>&1 ||
    fail "vacuum timeout: a VACUUM with none"
  t1=$(uptime_ms)
  out=$(local_psql -c "set statement_timeout = '20ms'" -c 'vacuum vac_cut' 2>&1)
  t2=$(uptime_ms)
  grep -q 'ERROR:  canceling statement due to statement timeout' <<< "$out" ||
    fail "vacuum timeout: part way: $out"
  ms=$((t1 - t0))
  [ $ms -lt $full_ms ] && full_ms=$ms
  ms=$((t2 - t1))
  [ $ms -lt $cut_ms ] && cut_ms=$ms
done
echo "full $full_ms ms, cut $cut_ms ms" >> "$work/vac_cut.out"
[ $((cut_ms * 2)) -lt "$full_ms" ] ||
  fail "vacuum timeout: cut short in $cut_ms ms, where a whole one takes $full_ms ms"
[ "$(local_psql -c 'select count(*), sum(a) from vac_cut')" = \
  '400000|80000200000' ] || fail "vacuum timeout: rows after one cut short"
local_psql -c 'drop table vac_cut' >> "$work/vac_cut.out" 2>&1

# Verify that a statement timeout fails a CHECKPOINT, and that the next one
# ends (../ISSUE.md 7.8).
# 1. Write a row, and CHECKPOINT with a statement_timeout of 1 ms, until one
#    fails with the timeout: 100 tries at most, as one can end in time.
# 2. Any other error fails the test at once.
# 3. A CHECKPOINT with no timeout ends.
for i in $(seq 100); do
  out=$(local_psql -c "insert into vac_to values (100000 + $i, 'x')" \
    -c "set statement_timeout = '1ms'" -c 'checkpoint' 2>&1)
  echo "checkpoint $i: $out" >> "$work/vac_to.out"
  grep -q 'CHECKPOINT' <<< "$out" || break
done
grep -q 'ERROR:  canceling statement due to statement timeout' <<< "$out" ||
  fail "checkpoint timeout: after $i tries: $out"
[ "$(local_psql -c 'checkpoint' 2>&1)" = 'CHECKPOINT' ] ||
  fail "checkpoint timeout: a CHECKPOINT after one that failed"
