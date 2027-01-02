# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that committed rows outlive an UPDATE that rolls back, after a
# VACUUM and a restart: an old row version's id is not used again
# (../ISSUE.md, issue 1.53).
# 1. Start the server. Make a table of 2,000 rows, update the first half,
#    and VACUUM it, which drops the rows' old versions.
# 2. Restart the server.
# 3. A session updates the second half, and holds its transaction open.
# 4. Read the table each half second for 4 s, while the row reaper runs each
#    second: each read counts 2,000 rows. The VACUUM cuts the links to the
#    old versions it drops (issue 2.32), so no pass follows one here:
#    sm1's test_chain.cc puts such a link back, and reaps by it.
# 5. The session rolls back: the table has its 2,000 rows, by a scan and by
#    the primary key.
# 6. Stop the server.
# Sourced by server.sh, with no server running.

# 1.
$digres -D "$work/data" -k "$work" -p "$port" > "$work/log_ov1" 2>&1 &
server=$!
server_ready $server "$work/log_ov1" || fail "old version id: start"
local_psql -v ON_ERROR_STOP=1 \
  -c 'create table ov (id int primary key, v text)' \
  -c "insert into ov select g, 'v' from generate_series(1, 2000) g" \
  -c "update ov set v = 'w' where id <= 1000" \
  -c 'vacuum ov' > "$work/ov.log" 2>&1 || fail "old version id: setup"
# 2. Stop it, and start it again.
kill -INT $server
wait $server || fail "old version id: first shutdown status"
$digres -D "$work/data" -k "$work" -p "$port" > "$work/log_ov2" 2>&1 &
server=$!
server_ready $server "$work/log_ov2" || fail "old version id: restart"
# 3.
held_start ov_a
held_send ov_a "begin; update ov set v = 'x' where id > 1000; select 'updated';"
held_wait ov_a updated || fail "old version id: the open update"
# 4.
for _ in $(seq 8); do
  n=$(local_psql -c 'select count(*) from ov' 2>&1)
  [ "$n" = 2000 ] || {
    fail "old version id: $n rows of 2000 beside an open update"
    break
  }
  sleep 0.5
done
# 5.
held_send ov_a "rollback; select 'rolled back';"
held_wait ov_a 'rolled back' || fail "old version id: the rollback"
held_end ov_a
n=$(local_psql -c 'select count(*), count(*) filter (where id > 1000) from ov' 2>&1)
[ "$n" = '2000|1000' ] || fail "old version id: $n after the rollback"
n=$(local_psql -c 'set enable_seqscan = off' \
  -c 'select count(*) from ov where id > 1000' 2>&1 | tail -1)
[ "$n" = 1000 ] || fail "old version id: $n by the primary key"
# 6.
kill -INT $server
wait $server || fail "old version id: shutdown status"
