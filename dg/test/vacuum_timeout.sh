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
