# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that VALIDATE CONSTRAINT of a foreign key reads both tables at one
# snapshot, while other sessions write them (../sm/XCTMGR.md §5.5, issue
# 1.49).
# 1. Make a parent table, and a child table whose row 99 has a key out of
#    line, and row 100 a parent that no other row has. The others refer to
#    k99999, the last parent in the key's order, so each makes the check
#    read the whole parent table: it is still running at step 3.
# 2. A session validates the foreign key, at READ COMMITTED and at
#    REPEATABLE READ.
# 3. Meanwhile, replace the long key; or delete child row 100, and then its
#    parent.
# 4. The check passes, and the foreign key is valid.
# 5. A child row with no parent still fails the check.
# Sourced by server.sh, using its held-session helpers.
fvw_long="(select string_agg(md5(g::text), '') from generate_series(1, 31) g)"
fvw_wide="(select string_agg(md5(g::text), '') from generate_series(1, 29) g)"
fvw_setup() {
  local_psql -q -v ON_ERROR_STOP=1 > "$work/fvw.log" 2>&1 <<EOF ||
create table fvw_p (k text primary key);
insert into fvw_p select 'k' || g from generate_series(1, 100000) g;
insert into fvw_p values ($fvw_long);
create table fvw_c (id int primary key, k text, a text, b text);
insert into fvw_c select g, 'k99999' from generate_series(1, 20) g;
insert into fvw_c values (99, $fvw_long, $fvw_wide, $fvw_wide),
  (100, 'k99998', '', '');
alter table fvw_c add constraint fvw_fk foreign key (k) references fvw_p
  not valid;
EOF
    fail "validate a foreign key: setup: $(tail -1 "$work/fvw.log")"
}
fvw_run=0
for fvw_level in 'read committed' 'repeatable read'; do
  for fvw_write in "update fvw_c set k = 'k1' where id = 99" \
    "delete from fvw_c where id = 100; delete from fvw_p where k = 'k99998'"
  do
    fvw_run=$((fvw_run + 1))
    fvw_what="validate a foreign key: $fvw_level: ${fvw_write%% *}"
    fvw_setup
    held_start fvw_$fvw_run
    held_send fvw_$fvw_run "set enable_hashjoin = off;
      set enable_mergejoin = off; set enable_indexscan = off;
      set enable_indexonlyscan = off; set enable_material = off;
      begin isolation level $fvw_level; select 'checking';
      alter table fvw_c validate constraint fvw_fk;
      commit; select 'checked';"
    held_wait fvw_$fvw_run checking || fail "$fvw_what: begin"
    sleep 0.1
    local_psql -q -v ON_ERROR_STOP=1 -c "$fvw_write" > "$work/fvw.log" 2>&1 ||
      fail "$fvw_what: the write: $(tail -1 "$work/fvw.log")"
    held_wait fvw_$fvw_run checked || fail "$fvw_what: no end"
    held_end fvw_$fvw_run
    ! grep ERROR "$work/fvw_$fvw_run.out" | cut -c1-200 | grep . ||
      fail "$fvw_what: the check failed"
    got=$(local_psql -c "select convalidated from pg_constraint
      where conname = 'fvw_fk'")
    [ "$got" = t ] || fail "$fvw_what: not valid"
    local_psql -q -c 'drop table fvw_c, fvw_p' > "$work/fvw.log" 2>&1 ||
      fail "$fvw_what: the drop"
  done
done
local_psql -q > "$work/fvw.log" 2>&1 <<'EOF'
create table fvw_p (k int primary key);
create table fvw_c (k int);
insert into fvw_c values (7);
alter table fvw_c add constraint fvw_fk foreign key (k) references fvw_p
  not valid;
alter table fvw_c validate constraint fvw_fk;
drop table fvw_c, fvw_p;
EOF
grep -q 'Key (k)=(7) is not present in table "fvw_p"' "$work/fvw.log" ||
  fail "validate a foreign key: missed a row with no parent"
