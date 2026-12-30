# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a lookup of a relation by its oid waits for no lock, in a
# session that has no descriptor of the relation (../ISSUE.md, dg issue 119).
# 1. Make a table with an index, a view on it, and a role with no privilege.
# 2. Session A renames the table and the view, which locks both exclusively,
#    and does not commit.
# 3. In a new session with a statement_timeout, the oids of the table, the
#    index and the view print as their names before the rename.
# 4. The role's LOCK TABLE ... NOWAIT is refused for its privilege, not for
#    the lock; and the owner's for the lock.
# 5. A new session knows the index by its oid alone, as one that has used the
#    table does (dg issue 120): its definition, its row of pg_class and of
#    pg_index, and its size.
# 6. A ends, which undoes it. After a rename that commits, the oids print as
#    the new names; after a drop, as numbers.
# 7. For 5 s, one session makes and drops a table, over and over, while three
#    others TRUNCATE it as a role with no privilege: each is told that it may
#    not, or that there is no such table, and never that the table "is not a
#    table", as a lookup that took it for a view would say (dg issue 122). A
#    fourth asks for an index on it. None gets an internal error, as a check
#    that finds the table gone gave (dg issue 125).
# Sourced by server.sh, using its server and held sessions.

# The names that the oids of the table, the index and the view print as, in
# a new session.
names_now() {
  local_psql -c "set statement_timeout = '5s'" \
    -c "select $nl_t::regclass, $nl_i::regclass, $nl_v::regclass" 2>&1 |
    tail -n 1
}
local_psql -v ON_ERROR_STOP=1 \
  -c 'create table nl_t (a int primary key, b int)' \
  -c 'create index nl_i on nl_t (b)' \
  -c 'create view nl_v as select a from nl_t' \
  -c 'create role nl_r' > "$work/nl.log" 2>&1 || fail "name lookup: setup"
nl_t=$(local_psql -c "select 'nl_t'::regclass::oid")
nl_i=$(local_psql -c "select 'nl_i'::regclass::oid")
nl_v=$(local_psql -c "select 'nl_v'::regclass::oid")
held_start nl_a
held_send nl_a "begin; alter table nl_t rename to nl_t2;
  alter view nl_v rename to nl_v2; select 'renamed';"
held_wait nl_a renamed || fail "name lookup: the rename"
got=$(names_now)
[ "$got" = 'nl_t|nl_i|nl_v' ] || fail "name lookup: under a rename: $got"
got=$(local_psql -c 'set role nl_r' -c 'begin; lock table nl_t nowait' 2>&1)
grep -q 'permission denied for table nl_t' <<< "$got" ||
  fail "name lookup: NOWAIT with no privilege: $got"
got=$(local_psql -c 'begin; lock table nl_t nowait' 2>&1)
grep -q 'could not obtain lock on relation "nl_t"' <<< "$got" ||
  fail "name lookup: NOWAIT: $got"
held_end nl_a
# Each in a session of its own, which has met no table.
index_now() {
  local_psql -c "$1" 2>&1 | tail -n 1
}
got=$(index_now "select pg_get_indexdef($nl_i)")
[ "$got" = 'CREATE INDEX nl_i ON public.nl_t USING btree (b)' ] ||
  [ "$got" = 'CREATE INDEX nl_i ON public.nl_t USING lsm (b)' ] ||
  fail "name lookup: the index's definition: $got"
got=$(index_now "select relname, relkind from pg_class where oid = $nl_i")
[ "$got" = 'nl_i|i' ] || fail "name lookup: the index in pg_class: $got"
got=$(index_now "select indrelid = $nl_t from pg_index
  where indexrelid = $nl_i")
[ "$got" = t ] || fail "name lookup: the index in pg_index: $got"
got=$(index_now "select pg_relation_size($nl_i) >= 0")
[ "$got" = t ] || fail "name lookup: the index's size: $got"
got=$(names_now)
[ "$got" = 'nl_t|nl_i|nl_v' ] || fail "name lookup: after a rollback: $got"
local_psql -v ON_ERROR_STOP=1 -c 'alter table nl_t rename to nl_t2' \
  -c 'alter view nl_v rename to nl_v2' >> "$work/nl.log" 2>&1
got=$(names_now)
[ "$got" = 'nl_t2|nl_i|nl_v2' ] || fail "name lookup: renamed: $got"
local_psql -v ON_ERROR_STOP=1 -c 'drop table nl_t2 cascade' \
  -c 'drop role nl_r' >> "$work/nl.log" 2>&1 || fail "name lookup: the drop"
got=$(names_now)
[ "$got" = "$nl_t|$nl_i|$nl_v" ] || fail "name lookup: dropped: $got"
local_psql -c 'create role nl_r' >> "$work/nl.log" 2>&1
yes 'create table nl_k (a int); drop table nl_k;' |
  timeout 5 psql -X -A -t -h "$work" -p "$port" -d postgres \
    > "$work/nl_make.out" 2>&1 &
nl_pids=($!)
for n in 1 2 3; do
  { echo 'set role nl_r;' && yes 'truncate nl_k;'; } |
    timeout 5 psql -X -A -t -h "$work" -p "$port" -d postgres \
      > "$work/nl_look$n.out" 2>&1 &
  nl_pids+=($!)
done
{ echo 'set role nl_r;' && yes 'create index on nl_k (a);'; } |
  timeout 5 psql -X -A -t -h "$work" -p "$port" -d postgres \
    > "$work/nl_look4.out" 2>&1 &
nl_pids+=($!)
wait "${nl_pids[@]}"
cat "$work"/nl_look[1234].out > "$work/nl_look.out"
grep -q 'permission denied for table nl_k' "$work/nl_look.out" ||
  fail "name lookup: no TRUNCATE met the table"
got=$(grep -c 'is not a table' "$work/nl_look.out")
[ "$got" = 0 ] || fail "name lookup: a dropped table taken for a view: $got"
grep -q 'must be owner of table nl_k' "$work/nl_look4.out" ||
  fail "name lookup: no CREATE INDEX met the table"
got=$(grep 'cache lookup failed' "$work/nl_look.out" | sort | uniq -c | head -3)
[ -z "$got" ] || fail "name lookup: an internal error: $got"
local_psql -c 'drop table if exists nl_k' -c 'drop role nl_r' \
  >> "$work/nl.log" 2>&1
