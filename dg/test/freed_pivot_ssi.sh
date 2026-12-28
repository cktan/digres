# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that SERIALIZABLE fails the read-only anomaly although an unrelated
# transaction ends in the middle of it (ISSUE 1.32). The mvcc scenario c37 is
# the same schedule in sm1.
# 1. Make ssi_x and ssi_y, a row of 0 in each, and ssi_z, empty.
# 2. Session t2 begins and reads ssi_x.
# 3. Another session updates ssi_x and commits, as T3 of the structure.
# 4. Session t1 begins and reads ssi_z, which takes its snapshot.
# 5. Session t2 updates ssi_y and commits.
# 6. Another session reads ssi_z and commits: T3's tracking is dropped.
# 7. Session t1 reads ssi_x, which is new, and ssi_y, which is old, and
#    commits: it must fail.
# Sourced by server.sh, using its held-session helpers.

local_psql -v ON_ERROR_STOP=1 -c "
  create table ssi_x(k int primary key, v int);
  create table ssi_y(k int primary key, v int);
  create table ssi_z(k int primary key, v int);
  insert into ssi_x values (1, 0);
  insert into ssi_y values (1, 0);" > "$work/freed-pivot.log" 2>&1 ||
  fail "freed pivot SSI: setup"
held_start fp_t2
held_start fp_t1
held_send fp_t2 "begin isolation level serializable;
  select 't2 read ' || v from ssi_x where k = 1;"
held_wait fp_t2 't2 read 0' || fail "freed pivot SSI: t2's read"
local_psql -v ON_ERROR_STOP=1 -c "begin isolation level serializable;
  update ssi_x set v = 20 where k = 1; commit;" >> "$work/freed-pivot.log" 2>&1 ||
  fail "freed pivot SSI: the first commit"
held_send fp_t1 "begin isolation level serializable;
  select 't1 began ' || count(*) from ssi_z;"
held_wait fp_t1 't1 began 0' || fail "freed pivot SSI: t1's begin"
held_send fp_t2 "update ssi_y set v = -11 where k = 1; commit;
  select 't2 done';"
held_wait fp_t2 't2 done' || fail "freed pivot SSI: t2's commit"
local_psql -v ON_ERROR_STOP=1 -c "begin isolation level serializable;
  select count(*) from ssi_z; commit;" >> "$work/freed-pivot.log" 2>&1 ||
  fail "freed pivot SSI: the unrelated transaction"
held_send fp_t1 "select 't1 read ' || x.v || ' ' || y.v from ssi_x x, ssi_y y;
  commit; select 't1 done';"
held_wait fp_t1 't1 done' || fail "freed pivot SSI: t1's commit"
held_end fp_t2
held_end fp_t1
! grep -q ERROR "$work/fp_t2.out" || fail "freed pivot SSI: t2 failed"
grep -q 't1 read 20 0' "$work/fp_t1.out" ||
  fail "freed pivot SSI: t1 did not read the schedule's values"
grep -q 'not serializable\|could not serialize' "$work/fp_t1.out" ||
  fail "freed pivot SSI: the anomaly committed"
local_psql -c 'drop table ssi_x, ssi_y, ssi_z' >> "$work/freed-pivot.log" 2>&1
