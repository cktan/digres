# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that DDL of one table from several sessions waits its turn, and is
# never a deadlock (../ISSUE.md, dg issue 126): each statement asks for the
# lock it ends with at once, not after it has read the table under a weaker
# one.
# 1. Three sessions each make 30 indexes on one table: none fails, and the
#    table has them all.
# 2. The same with ADD COLUMN, 30 each.
# 3. Three sessions each give a table of their own 15 foreign keys to one
#    other table: none fails.
# 4. While a session reads a table in a transaction, a role that does not own
#    it is refused an ALTER TABLE at once, and does not wait for the lock.
# 5. Three sessions make an index or add a column for 2 s while one makes and
#    drops the table: each is done, or told that there is no such table.
# Sourced by server.sh, using its server and held sessions.

# Three sessions at once, each running n statements, "N" in them a number of
# their own, and "S" the session's: their errors, counted.
ddl_three() {
  local n=$1 r i pids=()
  for r in 1 2 3; do
    for ((i = 0; i < n; i++)); do
      sed "s/N/${r}_$i/g; s/S/$r/g" <<< "$2"
    done | timeout 60 psql -X -A -t -h "$work" -p "$port" -d postgres \
      > "$work/dd_$r.out" 2>&1 &
    pids+=($!)
  done
  wait "${pids[@]}"
  grep -h '^ERROR' "$work"/dd_[123].out | sort | uniq -c | head -3
}
local_psql -v ON_ERROR_STOP=1 -c 'create table dd_t (a int, b int)' \
  -c 'insert into dd_t select g, g from generate_series(1, 100) g' \
  -c 'create table dd_p (a int primary key)' \
  -c 'create table dd_c1 (a int)' -c 'create table dd_c2 (a int)' \
  -c 'create table dd_c3 (a int)' -c 'create role dd_r' \
  > "$work/dd.log" 2>&1 || fail "DDL at once: setup"
got=$(ddl_three 30 'create index dd_iN on dd_t (a);')
[ -z "$got" ] || fail "DDL at once: CREATE INDEX: $got"
got=$(ddl_three 30 'alter table dd_t add column cN int;')
[ -z "$got" ] || fail "DDL at once: ADD COLUMN: $got"
got=$(ddl_three 15 'alter table dd_cS add constraint fN foreign key (a)
  references dd_p;')
[ -z "$got" ] || fail "DDL at once: ADD FOREIGN KEY: $got"
got=$(local_psql -c "select
  (select count(*) from pg_index where indrelid = 'dd_t'::regclass),
  (select count(*) from pg_attribute where attrelid = 'dd_t'::regclass
     and attnum > 0)")
[ "$got" = '90|92' ] || fail "DDL at once: the table: $got"
held_start dd_a
held_send dd_a "begin; select 'reads' from dd_t limit 1;"
held_wait dd_a reads || fail "DDL at once: the reader"
got=$(local_psql -c 'set role dd_r' -c "set statement_timeout = '5s'" \
  -c 'alter table dd_t add column x int' 2>&1 | tail -n 1)
[ "$got" = 'ERROR:  must be owner of table dd_t' ] ||
  fail "DDL at once: a role that does not own the table: $got"
held_end dd_a
yes 'create table dd_k (a int); drop table dd_k;' |
  timeout 2 psql -X -A -t -h "$work" -p "$port" -d postgres \
    > "$work/dd_make.out" 2>&1 &
dd_pids=($!)
for n in 1 2 3; do
  yes 'create index on dd_k (a); alter table dd_k add column b int;' |
    timeout 2 psql -X -A -t -h "$work" -p "$port" -d postgres \
      > "$work/dd_$n.out" 2>&1 &
  dd_pids+=($!)
done
wait "${dd_pids[@]}"
got=$(grep -h '^ERROR' "$work"/dd_[123].out |
  grep -vxF -e 'ERROR:  relation "dd_k" does not exist' \
    -e 'ERROR:  column "b" of relation "dd_k" already exists' |
  sort | uniq -c | head -3)
[ -z "$got" ] || fail "DDL at once: beside a DROP: $got"
local_psql -c 'drop table if exists dd_k' \
  -c 'drop table dd_t, dd_c1, dd_c2, dd_c3, dd_p' -c 'drop role dd_r' \
  >> "$work/dd.log" 2>&1
