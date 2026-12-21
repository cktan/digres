#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify bench.oltp/run.sh reports a median only when every round of every
# script has succeeded, and else names the run that failed (dg issue 69).
#
# 1. Copy run.sh to a directory of its own, as it removes the build/run beside
#    it, and make a PostgreSQL install of stubs: a server that only says it is
#    ready, and a pgbench that takes its result from a file, one line a run:
#    its exit status, then its tps, or none.
# 2. Three rounds of 10, 30 and 90 tps: the median is 30, and the status 0.
# 3. The second round fails with no tps: the status is not 0, the error names
#    the round and its log, the log has pgbench's error, and no table is made.
# 4. The same when it fails and prints a tps, as pgbench does when some of its
#    clients abort; when it succeeds and prints none; and when every round
#    fails.
# 5. No server is left running after any of them.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$here/build"
work=$(mktemp -d "$here/build/run_fails.XXXXXX")
trap 'rm -rf "$work"' EXIT
fail() {
  echo "run_fails: FAILED ($1)"
  cat "$work/out" 2> /dev/null || true
  exit 1
}

# 1. The copy and the stubs.
mkdir -p "$work/oltp" "$work/pg/bin"
cp "$here/run.sh" "$work/oltp/run.sh"
cat > "$work/pg/bin/initdb" << 'STUB'
#!/bin/bash
mkdir -p "$2"
STUB
# A shell starts a background command with SIGINT ignored, and a shell script
# cannot trap it then: python can.
cat > "$work/pg/bin/postgres" << 'STUB'
#!/usr/bin/env python3
import os, signal, sys
signal.signal(signal.SIGINT, lambda *_: sys.exit(0))
open(os.environ['STUB'] + '/pid', 'w').write(str(os.getpid()))
print('ready to accept connections', flush=True)
signal.pause()
STUB
cat > "$work/pg/bin/psql" << 'STUB'
#!/bin/bash
echo off
STUB
cat > "$work/pg/bin/pgbench" << 'STUB'
#!/bin/bash
case " $* " in *" -i "*) exit 0 ;; esac
n=$(($(cat "$STUB/n") + 1))
echo "$n" > "$STUB/n"
read -r status tps <<< "$(sed -n "${n}p" "$STUB/runs")"
[ -n "$tps" ] && echo "tps = $tps (without initial connection time)"
[ "$status" = 0 ] || echo "pgbench: error: a stub's failure" >&2
exit "$status"
STUB
chmod +x "$work"/pg/bin/*

# Run run.sh on the stubs with the results $1, a line a run; its status is in
# rc and its output in $work/out. One script's worth of lines is a round.
drive() {
  printf '%b' "$1" > "$work/runs"
  echo 0 > "$work/n"
  rc=0
  STUB=$work PG18=$work/pg CLIENTS=1 ROUNDS=3 bash "$work/oltp/run.sh" pg \
    > "$work/out" 2>&1 || rc=$?
  # 5. The server is gone.
  ! kill -0 "$(cat "$work/pid")" 2> /dev/null || fail "a server is left"
}
# The three scripts of a round, each with the result $1.
round() {
  printf '%s\\n%s\\n%s\\n' "$1" "$1" "$1"
}
# The results $1 fail at the second round, whose log has $2.
fails() {
  drive "$1"
  [ "$rc" != 0 ] || fail "$3: status 0"
  ! grep -q 'median tps' "$work/out" || fail "$3: a table"
  grep -q "tpcb-like failed on pg with 1 clients, round $2;" "$work/out" ||
    fail "$3: the run is not named"
  log=$(sed -n 's/.*; see \(.*\)$/\1/p' "$work/out")
  [ -f "$log" ] || fail "$3: no log"
}

# 2.
drive "$(round '0 10')$(round '0 30')$(round '0 90')"
[ "$rc" = 0 ] || fail "three good rounds: status $rc"
[ "$(grep -c '^\(tpcb-like\|simple-update\|select-only\)  *30$' \
  "$work/out")" = 3 ] || fail "three good rounds: not a median of 30"
# 3.
fails "$(round '0 10')$(round '2')$(round '0 90')" 2 "a round with no tps"
grep -q "a stub's failure" "$log" || fail "the log has no error"
# 4.
fails "$(round '0 10')$(round '2 30')$(round '0 90')" 2 "a round cut short"
fails "$(round '0 10')$(round '0')$(round '0 90')" 2 "no tps, status 0"
fails "$(round '2')$(round '2')$(round '2')" 1 "every round"
echo "run_fails: PASSED"
