# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a role that is not a superuser is refused a parameter that only
# a superuser may set, with PostgreSQL's error, 42501 (../ISSUE.md, dg issue
# 111).
# 1. Make a role that may log in, and a superuser role.
# 2. The role is refused each way to set or reset such a parameter, and each
#    ALTER SYSTEM, of any parameter.
# 3. The role sets a parameter that any role may, and has a privilege for
#    none: has_parameter_privilege() is true for a superuser alone.
# 4. The role is refused a connection that sets such a parameter, and not
#    one that sets another.
# 5. A superuser sets it.
# Sourced by server.sh, using its server.

local_psql -v ON_ERROR_STOP=1 \
  -c "create role pp_none login password 'pw'" \
  -c 'create role pp_super superuser' \
  -c 'grant create on schema public to pp_none' > "$work/pp.log" 2>&1 ||
  fail "parameter privileges: setup"

# pp_as ROLE WANT STMT: ROLE's statement ends with WANT, its last line but
# those that say where the error is.
pp_as() {
  local got
  got=$(local_psql -v VERBOSITY=verbose -c "set role $1" -c "$3" 2>&1 |
    grep -v '^LOCATION' | tail -n 1)
  echo "$1: $3: $got" >> "$work/pp.log"
  [ "$got" = "$2" ] || fail "parameter privileges: $1: $3: $got"
}

no='ERROR:  42501: permission denied to set parameter'
pp_as pp_none "$no \"log_statement\"" "set log_statement = 'none'"
pp_as pp_none "$no \"log_statement\"" 'set log_statement to default'
pp_as pp_none "$no \"log_statement\"" "begin; set local log_statement = 'none'"
pp_as pp_none "$no \"log_statement\"" 'reset log_statement'
pp_as pp_none "$no \"log_statement\"" \
  "select set_config('log_statement', 'none', false)"
pp_as pp_none "$no \"log_min_duration_statement\"" \
  'set log_min_duration_statement = 5'
pp_as pp_none "$no \"log_statement\"" "alter system set log_statement = 'none'"
pp_as pp_none "$no \"work_mem\"" "alter system set work_mem = '1MB'"
pp_as pp_none "$no \"work_mem\"" 'alter system reset work_mem'
pp_as pp_none "$no \"log_statement\"" "create function pp_f() returns int
  language sql set log_statement = 'none' as 'select 1'"
pp_as pp_none SET "set work_mem = '1MB'"
pp_as pp_none f "select has_parameter_privilege('log_statement', 'set')"
pp_as pp_none f "select has_parameter_privilege('work_mem', 'alter system')"
pp_as pp_none t \
  "select has_parameter_privilege('pp_super', 'log_statement', 'set')"
got=$(PGPASSWORD=pw PGOPTIONS='-c log_statement=none' \
  local_psql -w -U pp_none -c 'select 1' 2>&1)
case $got in
*'FATAL:  permission denied to set parameter "log_statement"') ;;
*) fail "parameter privileges: a connection: $got" ;;
esac
got=$(PGPASSWORD=pw PGOPTIONS='-c work_mem=2MB' \
  local_psql -w -U pp_none -c 'show work_mem' 2>&1)
[ "$got" = 2MB ] || fail "parameter privileges: a connection's work_mem: $got"
pp_as pp_super SET "set log_statement = 'none'"
local_psql -c 'revoke create on schema public from pp_none' \
  -c 'drop role pp_none, pp_super' >> "$work/pp.log" 2>&1 ||
  fail "parameter privileges: cleanup"
