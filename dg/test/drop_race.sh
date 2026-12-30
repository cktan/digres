# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a DROP that loses a race to another DROP finds no such object,
# and gets no internal error and no deadlock (../ISSUE.md, dg issue 129).
# 1. Make a table with two indexes, a view, a sequence and a role with no
#    privilege.
# 2. A session reads the table, and holds its transaction open. Two others
#    drop an index each, and wait. The reader commits: both indexes go.
# 3. For a table, a view, an index and a sequence: a session drops it, and
#    does not commit. Two others drop it, one with IF EXISTS, and wait. The
#    first commits: one is told that there is no such object, and the other
#    skips it.
# 4. For 3 s, for each kind, one session makes and drops an object, over and
#    over, while two others drop it as the role with no privilege, one with
#    IF EXISTS. Each is told that it is not the owner, or that there is no
#    such object, and nothing else.
# 5. A DROP of two objects waits for the first, and another session makes
#    the second meanwhile: the DROP drops it too, though it is newer than
#    the statement (../ISSUE.md, issue 1.51). For a table with a sequence
#    of its own, a view that CASCADE finds, an index of each kind on a new
#    table, and a sequence.
# 6. Beside 200 sequences, two sessions make and drop a sequence each, over
#    and over, for 3 s. A third drops a table and rolls back, and a fourth
#    drops a column of another one: each DROP passes over a sequence that
#    goes while it looks for its own (../ISSUE.md, issue 1.55).
# Sourced by server.sh, using its server, and its held and background
# sessions.

local_psql -v ON_ERROR_STOP=1 \
  -c 'create table dr_t (a int, b int)' \
  -c 'create index dr_i1 on dr_t (a)' -c 'create index dr_i2 on dr_t (b)' \
  -c 'create role dr_r' > "$work/dr.log" 2>&1 || fail "drop race: setup"

# 2. Two indexes of one table.
held_start dr_a
held_send dr_a "begin; select count(*) from dr_t; select 'reads';"
held_wait dr_a reads || fail "drop race: the reader"
bg_start dr_b -c 'drop index dr_i1'
bg_start dr_c -c 'drop index dr_i2'
bg_waiting dr_b || fail "drop race: the first DROP INDEX did not wait"
bg_waiting dr_c || fail "drop race: the second DROP INDEX did not wait"
held_send dr_a "commit;"
held_end dr_a
for s in dr_b dr_c; do
  bg_end $s || fail "drop race: two DROP INDEX: $s did not end"
  [ "$(cat "$work/$s.out")" = 'DROP INDEX' ] ||
    fail "drop race: two DROP INDEX: $(cat "$work/$s.out")"
done

# 3. An object that another session dropped first.
while IFS='|' read -r kind make; do
  local_psql -c "$make" >> "$work/dr.log" 2>&1
  held_start "dr_$kind"
  held_send "dr_$kind" "begin; drop $kind dr_x; select 'dropped';"
  held_wait "dr_$kind" dropped || fail "drop race: $kind: the first DROP"
  bg_start dr_b -c "drop $kind dr_x"
  bg_start dr_c -c "drop $kind if exists dr_x"
  bg_waiting dr_b || fail "drop race: $kind: DROP did not wait"
  bg_waiting dr_c || fail "drop race: $kind: IF EXISTS did not wait"
  held_send "dr_$kind" "commit;"
  held_end "dr_$kind"
  bg_end dr_b # its psql fails, as it must: what it printed is checked
  bg_end dr_c || fail "drop race: $kind: IF EXISTS did not end"
  got=$(cat "$work/dr_b.out")
  [ "$got" = "ERROR:  $kind \"dr_x\" does not exist" ] ||
    fail "drop race: $kind: $got"
  got=$(cat "$work/dr_c.out")
  [ "$got" = "NOTICE:  $kind \"dr_x\" does not exist, skipping
DROP ${kind^^}" ] || fail "drop race: $kind, IF EXISTS: $got"
done << 'OUT'
table|create table dr_x (a int)
view|create view dr_x as select a from dr_t
index|create index dr_x on dr_t (a)
sequence|create sequence dr_x
OUT

# 4. A role that may not drop it.
pids=()
while IFS='|' read -r kind make; do
  timeout 3 psql -X -A -t -q -h "$work" -p "$port" -d postgres \
    < <(yes "$make drop $kind dr_$kind;") > "$work/dr_$kind.make" 2>&1 &
  pids+=($!)
  for if in '' 'if exists'; do
    timeout 3 psql -X -A -t -q -h "$work" -p "$port" -d postgres \
      < <(echo 'set role dr_r;'; yes "drop $kind $if dr_$kind;") \
      > "$work/dr_$kind${if:+_if}.race" 2>&1 &
    pids+=($!)
  done
done << 'OUT'
table|create table dr_table (a int);
view|create view dr_view as select 1 as a;
index|create index dr_index on dr_t (a);
sequence|create sequence dr_sequence;
OUT
wait "${pids[@]}"
for kind in table view index sequence; do
  cat "$work/dr_$kind.race" "$work/dr_${kind}_if.race" > "$work/dr_all"
  grep -q "must be owner of $kind dr_$kind" "$work/dr_all" ||
    fail "drop race: $kind: no DROP met it"
  got=$(grep -v -e "^ERROR:  must be owner of $kind dr_$kind\$" \
    -e "^ERROR:  $kind \"dr_$kind\" does not exist\$" \
    -e "^NOTICE:  $kind \"dr_$kind\" does not exist, skipping\$" \
    "$work/dr_all" | sort | uniq -c | head -n 3)
  [ -z "$got" ] || fail "drop race: $kind: $got"
done

# 5. An object newer than the statement.
n=0
while IFS='|' read -r hold drop make; do
  n=$((n + 1))
  local_psql -c 'create table dr_1 (a int)' \
    -c 'create index dr_i on dr_1 (a)' -c 'create sequence dr_s' \
    >> "$work/dr.log" 2>&1
  held_start dr_n$n
  held_send dr_n$n "begin; $hold; select 'holds';"
  held_wait dr_n$n holds || fail "drop race: newer: the holder: $hold"
  bg_start dr_b -c "$drop"
  bg_waiting dr_b || fail "drop race: newer: did not wait: $drop"
  local_psql -v ON_ERROR_STOP=1 -c "$make" >> "$work/dr.log" 2>&1 ||
    fail "drop race: newer: $make"
  held_send dr_n$n "rollback;"
  held_end dr_n$n
  bg_end dr_b || fail "drop race: newer: $drop: $(cat "$work/dr_b.out")"
  got=$(local_psql -c "select count(*) from pg_class
    where relname like 'dr\_new%'")
  [ "$got" = 0 ] || fail "drop race: newer: $drop: $got left"
  local_psql -c 'drop table if exists dr_1, dr_2 cascade' \
    -c 'drop sequence if exists dr_s' >> "$work/dr.log" 2>&1
done << 'OUT'
lock table dr_1|drop table dr_1, dr_new|create table dr_new (a int primary key, b serial)
lock table dr_1|drop table dr_1, dr_new_t cascade|create table dr_new_t (a int); create view dr_new_v as select a from dr_new_t
lock table dr_1|drop index dr_i, dr_new|create table dr_2 (a int); insert into dr_2 values (1); create index dr_new on dr_2 (a)
lock table dr_1|drop index dr_i, dr_new|create table dr_2 (a int); insert into dr_2 values (1); create index dr_new on dr_2 using lsm (a)
drop sequence dr_s|drop sequence dr_s, dr_new|create sequence dr_new
OUT

# 6. Sequences that go while a table looks for its own.
local_psql -v ON_ERROR_STOP=1 -c 'create table dr_own1 (a serial, b int)' \
  -c 'create table dr_own2 (a serial, b int)' >> "$work/dr.log" 2>&1 ||
  fail "drop race: sequences: setup"
for i in $(seq 200); do echo "create sequence dr_q$i;"; done |
  local_psql -v ON_ERROR_STOP=1 >> "$work/dr.log" 2>&1 ||
  fail "drop race: sequences: the 200"
pids=()
while IFS='|' read -r name sql; do
  timeout 3 psql -X -A -t -q -h "$work" -p "$port" -d postgres \
    < <(yes "$sql") > "$work/dr_$name.race" 2>&1 &
  pids+=($!)
done << 'OUT'
seq1|create sequence dr_z1; drop sequence dr_z1;
seq2|create sequence dr_z2; drop sequence dr_z2;
own1|begin; drop table dr_own1; select 'dropped'; rollback;
own2|begin; alter table dr_own2 drop column a; select 'dropped'; rollback;
OUT
wait "${pids[@]}"
for name in seq1 seq2 own1 own2; do
  got=$(grep -v '^dropped$' "$work/dr_$name.race" | sort | uniq -c | head -n 3)
  [ -z "$got" ] || fail "drop race: sequences: $name: $got"
done
for name in own1 own2; do
  grep -q '^dropped$' "$work/dr_$name.race" ||
    fail "drop race: sequences: $name: no DROP ran"
done
{
  for i in $(seq 200); do echo "drop sequence dr_q$i;"; done
  echo 'drop table dr_own1, dr_own2; drop sequence if exists dr_z1, dr_z2;'
} | local_psql >> "$work/dr.log" 2>&1

local_psql -c 'drop table if exists dr_t, dr_table cascade' \
  -c 'drop view if exists dr_view' -c 'drop sequence if exists dr_sequence' \
  -c 'drop role dr_r' >> "$work/dr.log" 2>&1
