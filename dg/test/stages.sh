#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# stages.sh -- run the stages of "make test" in dg side by side, each to a
# log of its own, as ../test.sh does for the parts.
#
#   test/stages.sh SQ_DIR [SLT_FILE...]
#
# SQ_DIR is sq's directory, whose tests check that digres parses as
# PostgreSQL does; the SLT_FILEs are the sqllogictest files to run. The
# stages share nothing: each has its own work directory under build/test
# or bench/build, its own server and its own port, and each stage's
# script says so. The binaries they need (build/digres, build/numbin,
# build/slt, sm's rel) are built before this script starts.
# A log is build/test/stages/STAGE.log; a failed stage's log is printed.
# STORE=col runs the stages that test the Column Store, STORE=row the
# others; a stage that tests both runs in each, and run.sh runs only its
# files of that store. With STORE not set, every stage runs.
# With DG_TEST_PORT set, each stage has a block of 10 ports of its own,
# from DG_TEST_PORT + 10 times its place in the list below, as the groups
# of server.sh add their number to the port of their stage.
# 1. Start each stage in the background, the longest first, so that a
#    long stage does not start last and leave the cores idle at the end.
# 2. As each ends, say whether it passed, and how long it took.
# 3. Print the log of each stage that failed.
# 4. Fail if one failed.
sq_dir=$1
shift
cd "$(dirname "$0")/.." || exit 1
logs=build/test/stages
rm -rf "$logs"
mkdir -p "$logs"
start=$SECONDS

# Stage NAME of STORE (col, row or both) runs the command given, to the
# log of its own, unless the STORE of this run is the other store. With
# DG_TEST_PORT set, the stage gets a block of ports of its own, by its
# place in the list, even if a stage before it does not run: two stages
# on one port cannot both bind it (dg issue 76).
declare -A pid_stage
place=0
stage() {
  local name=$1 store=$2
  shift 2
  local port=${DG_TEST_PORT:+$((DG_TEST_PORT + 10 * place++))}
  [ -n "$STORE" ] && [ "$store" != both ] && [ "$store" != "$STORE" ] &&
    return
  DG_TEST_PORT=$port "$@" > "$logs/$name.log" 2>&1 &
  pid_stage[$!]=$name
}

# 1. Each stage, the longest first.
stage pgregress row test/pgregress/pgregress.py -j 4 test
stage server both test/server.sh
stage fx_scan col test/fx_scan.sh
stage fx_decimal col test/fx_decimal.sh
stage run both test/run.sh
stage estimate_drift both test/estimate_drift.sh
stage slt row test/slt.sh "$@"
stage initdb row test/initdb.sh
stage colcursor col test/colcursor.sh
stage fx_log_cancel col test/fx_log_cancel.sh
stage free_port row test/free_port.sh
stage sq_parse row env SQ_PARSE="$PWD/build/digres --parse" "$sq_dir/test/run.sh"
stage sqldiff_test row test/sqldiff_test.py

# 2. Each stage as it ends.
failed=()
while [ ${#pid_stage[@]} -gt 0 ]; do
  wait -n -p done_pid "${!pid_stage[@]}"
  rc=$?
  name=${pid_stage[$done_pid]}
  unset "pid_stage[$done_pid]"
  if [ $rc -eq 0 ]; then
    echo "$name: PASSED ($((SECONDS - start)) s)"
  else
    echo "$name: FAILED ($((SECONDS - start)) s; see $logs/$name.log)"
    failed+=("$name")
  fi
done

# 3. What each failed stage said.
for name in "${failed[@]}"; do
  echo "==== $name ===="
  cat "$logs/$name.log"
done

# 4. The result.
[ ${#failed[@]} -eq 0 ]
