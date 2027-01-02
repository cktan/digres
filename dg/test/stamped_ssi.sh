# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that SERIALIZABLE fails a write skew after a third write moved the
# version the reader passes (ISSUE 1.88), by an update or by a delete (ISSUE
# 8.1). The mvcc scenarios c38 and c41 are the same schedules in sm1.
# 1. Make skew_x and skew_y, a row of 0 in each, and skew_z, empty.
# 2. Session t1 begins and reads skew_z, which takes its snapshot.
# 3. Another session reads skew_y, sets skew_x, and commits.
# 4. A third session adds 1 to skew_x, and commits.
# 5. Session t1 reads skew_x, which is old, sets skew_y, and commits: it
#    must fail.
# 6. Drop the tables, and do steps 1 to 5 again, with the third session
#    deleting the row of skew_x.
# Sourced by server.sh, using its held-session helpers.

for third in 'update skew_x set v = v + 1 where k = 1' \
  'delete from skew_x where k = 1'; do
  local_psql -v ON_ERROR_STOP=1 -c "
    create table skew_x(k int primary key, v int);
    create table skew_y(k int primary key, v int);
    create table skew_z(k int primary key, v int);
    insert into skew_x values (1, 0);
    insert into skew_y values (1, 0);" >> "$work/stamped-ssi.log" 2>&1 ||
    fail "stamped SSI, $third: setup"
  held_start st_t1
  held_send st_t1 "begin isolation level serializable;
    select 't1 began ' || count(*) from skew_z;"
  held_wait st_t1 't1 began 0' || fail "stamped SSI, $third: t1's begin"
  local_psql -v ON_ERROR_STOP=1 -c "begin isolation level serializable;
    select v from skew_y where k = 1;
    update skew_x set v = 10 where k = 1; commit;" \
    >> "$work/stamped-ssi.log" 2>&1 ||
    fail "stamped SSI, $third: the second commit"
  local_psql -v ON_ERROR_STOP=1 -c "begin isolation level serializable;
    $third; commit;" \
    >> "$work/stamped-ssi.log" 2>&1 ||
    fail "stamped SSI, $third: the third commit"
  held_send st_t1 "select 't1 read ' || v from skew_x where k = 1;
    update skew_y set v = 100 where k = 1; commit; select 't1 done';"
  held_wait st_t1 't1 done' || fail "stamped SSI, $third: t1's commit"
  held_end st_t1
  rm -f "$work/st_t1.in"
  grep -q 't1 read 0' "$work/st_t1.out" ||
    fail "stamped SSI, $third: t1 did not read the old value"
  grep -q 'not serializable\|could not serialize' "$work/st_t1.out" ||
    fail "stamped SSI, $third: the write skew committed"
  local_psql -c 'drop table skew_x, skew_y, skew_z' \
    >> "$work/stamped-ssi.log" 2>&1
done
