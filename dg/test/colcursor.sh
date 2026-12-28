#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that ../../bench/micro/colcursor.sh stops, with a failure, when a load
# fails, and does not time a query on missing data.
# 1. Make a tree with a copy of the script, and stubs for the release
#    server, psql and pgbench: the server starts, psql says assertions are
#    off and counts 0 rows, and pgbench succeeds and counts its calls.
# 2. Make each load of psql fail: the script exits with a failure, and
#    pgbench is not called.
# 3. As a control, make the loads succeed: the script exits 0, and
#    pgbench is called.
# Run by the test target of dg/Makefile; a stub below is a shell script.
cd "$(dirname "$0")/.." || exit 1
work=$PWD/build/test/colcursor
rm -rf "$work"
mkdir -p "$work/bench/micro" "$work/dg/build" "$work/bin"
cp ../bench/micro/colcursor.sh "$work/bench/micro/colcursor.sh"
failed=0

# Step 1: the stubs. The server's log says it is ready, and it runs until
# the script kills it.
cat > "$work/dg/build/digres-release" <<'EOF'
#!/bin/bash
if [ "$1" = --init ]; then mkdir -p "$2"; exit 0; fi
echo "database system is ready to accept connections"
exec sleep 600
EOF
# psql: "-Atc" is a query, and any other call is a load, which reads its
# standard input and fails if STUB_LOAD_STATUS says so.
cat > "$work/bin/psql" <<'EOF'
#!/bin/bash
for a in "$@"; do
  [ "$a" = -Atc ] && query=1
done
if [ -n "$query" ]; then
  case ${*: -1} in
  "show debug_assertions") echo off ;;
  *) echo 0 ;;
  esac
  exit 0
fi
cat > /dev/null
exit "${STUB_LOAD_STATUS:-0}"
EOF
cat > "$work/bin/pgbench" <<'EOF'
#!/bin/bash
echo x >> "$STUB_PGBENCH_CALLS"
echo "latency average = 1.00 ms"
exit 0
EOF
chmod +x "$work/dg/build/digres-release" "$work/bin/psql" "$work/bin/pgbench"

# Run the script with the stubs, loads ending with status $1, on port $2:
# its exit status is in $status, and the calls pgbench had in $calls.
run_script() {
  : > "$work/pgbench.calls"
  STUB_LOAD_STATUS=$1 STUB_PGBENCH_CALLS=$work/pgbench.calls \
    PGBIN=$work/bin PORT=$2 SECONDS_PER=1 \
    "$work/bench/micro/colcursor.sh" > "$work/out.$1" 2> "$work/err.$1"
  status=$?
  calls=$(wc -l < "$work/pgbench.calls")
}

# Step 2: each load fails.
run_script 1 55471
if [ "$status" = 0 ] || [ "$calls" != 0 ]; then
  echo "colcursor: FAILED (loads that fail: exit $status, $calls pgbench calls;" \
    "see $work/out.1)"
  failed=1
fi
# Step 3: the control.
run_script 0 55472
if [ "$status" != 0 ] || [ "$calls" = 0 ]; then
  echo "colcursor: FAILED (loads that succeed: exit $status, $calls pgbench" \
    "calls; see $work/err.0)"
  failed=1
fi
[ $failed = 0 ] && echo "colcursor: PASSED"
exit $failed
