# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that an ALTER ROLE does not undo what another session committed
# to the role since it read it (../ISSUE.md, issue 1.137).
# 1. Make a superuser role for each case.
# 2. A session changes its password, with so many iterations of SCRAM that
#    the hash, between the read of the role and its change, takes seconds.
# 3. While it does, take SUPERUSER from the role, rename it, or drop it.
# 4. The change of the password fails, and the role is as step 3 left it.
# Sourced by server.sh, using its server and background statements.

rc_roles='rc_super rc_name rc_drop'
for role in $rc_roles; do
  local_psql -v ON_ERROR_STOP=1 -c "create role $role superuser" \
    >> "$work/rc.log" 2>&1 || fail "role change race: $role: setup"
  bg_start "s_$role" -c 'set scram_iterations = 5000000' \
    -c "alter role $role password 'x'"
done
# Each reads its role in the second that this waits, and then hashes.
for role in $rc_roles; do
  bg_waiting "s_$role" || fail "role change race: $role: the hash is over"
done
local_psql -v ON_ERROR_STOP=1 -c 'alter role rc_super nosuperuser' \
  -c 'alter role rc_name rename to rc_name2' -c 'drop role rc_drop' \
  >> "$work/rc.log" 2>&1 ||
  fail "role change race: a change: $(cat "$work/rc.log")"
for role in $rc_roles; do
  wait "${bg_pid[s_$role]}"
  grep -q '^DETAIL:  Another session changed a role' "$work/s_$role.out" ||
    fail "role change race: $role: $(cat "$work/s_$role.out")"
done
got=$(local_psql -c "select rolname, rolsuper from pg_roles
  where rolname like 'rc\_%' order by 1")
[ "$got" = $'rc_name2|t\nrc_super|f' ] || fail "role change race: now '$got'"
local_psql -v ON_ERROR_STOP=1 -c 'drop role rc_super, rc_name2' \
  >> "$work/rc.log" 2>&1 || fail "role change race: cleanup"
