#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify bench/suites/oltp/run.sh reports a median only when every round of every
# script has succeeded, and else names the run that failed (dg issue 69); that
# it refuses a count of rounds or clients that gives no run (dg issue 95) and
# a run beside another (dg issue 70); and that it leaves no server, client or
# socket directory, however it ends (dg issue 71).
#
# 1. Copy run.sh to a directory of its own, as it removes the build/run beside
#    it, and make a PostgreSQL install of stubs: a server that only says it is
#    ready, and a pgbench that takes its result from a file, one line a run:
#    its exit status, then its tps, or none. pgbench waits while the file
#    pause names its run, or its load.
# 2. Three rounds of 10, 30 and 90 tps: the median is 30, and the status 0.
# 3. The second round fails with no tps: the status is not 0, the error names
#    the round and its log, the log has pgbench's error, and no table is made.
# 4. The same when it fails and prints a tps, as pgbench does when some of its
#    clients abort; when it succeeds and prints none; and when every round
#    fails.
# 5. After any run, its server and its socket directory are gone.
# 6. No rounds, rounds or clients that are no number, no clients, and a system
#    that is not one: the status is not 0, no server starts, and the data of
#    the run before stays.
# 7. While a run waits in its load, a second one, at another port, is refused,
#    and the first one's data stays: the first then ends with its table.
# 8. SIGTERM to a run that waits in its load, and in a measured round: it ends
#    at once, though its pgbench does not, with status 143, and pgbench, the
#    server and the socket directory are gone.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$here/build"
work=$(mktemp -d "$here/build/run_fails.XXXXXX")
# What a failed check leaves is stopped too, so that it holds no file here.
trap 'rm -f "$work/pause"
  for f in pid client; do
    [ ! -s "$work/$f" ] || kill -TERM "$(cat "$work/$f")" 2> /dev/null || true
  done
  rm -rf "$work"' EXIT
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
open(os.environ['STUB'] + '/sock', 'w').write(sys.argv[sys.argv.index('-k') + 1])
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
# Wait while the file pause has $1.
hold() {
  echo $$ > "$STUB/client"
  while [ "$(cat "$STUB/pause" 2> /dev/null)" = "$1" ]; do sleep 0.05; done
}
case " $* " in *" -i "*) hold load; exit 0 ;; esac
n=$(($(cat "$STUB/n") + 1))
echo "$n" > "$STUB/n"
hold "$n"
read -r status tps <<< "$(sed -n "${n}p" "$STUB/runs")"
[ -n "$tps" ] && echo "tps = $tps (without initial connection time)"
[ "$status" = 0 ] || echo "pgbench: error: a stub's failure" >&2
exit "$status"
STUB
chmod +x "$work"/pg/bin/*

# Start run.sh on the stubs with the results $1, a line a run, in the
# background: its output goes to $work/out.
launch() {
  printf '%b' "$1" > "$work/runs"
  echo 0 > "$work/n"
  rm -f "$work/pid" "$work/client"
  STUB=$work PG18=$work/pg CLIENTS=1 ROUNDS=3 bash "$work/oltp/run.sh" pg \
    > "$work/out" 2>&1 &
  driver=$!
}
# Whether the command $@ succeeds in ten seconds.
soon() {
  for _ in $(seq 200); do
    "$@" && return 0
    sleep 0.05
  done
  return 1
}
gone() { ! kill -0 "$1" 2> /dev/null; }
# Wait for the driver, ten seconds at most: its status is in rc.
finish() {
  soon gone "$driver" || fail "the driver does not end"
  rc=0
  wait "$driver" || rc=$?
  # 5.
  gone "$(cat "$work/pid")" || fail "a server is left"
  [ ! -e "$(cat "$work/sock")" ] || fail "a socket directory is left"
}
# Run run.sh to its end, as launch() starts it.
drive() {
  launch "$1"
  finish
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
good=$(round '0 10')$(round '0 30')$(round '0 90')
# 6.
refused() { # what, then run.sh's settings, and its argument last
  local what=$1 arg=${!#}
  touch "$work/oltp/build/run/marker"
  rm -f "$work/pid"
  rc=0
  env STUB="$work" PG18="$work/pg" DIGRES="$work/none" "${@:2:$#-2}" \
    timeout 10 bash "$work/oltp/run.sh" "$arg" > "$work/out" 2>&1 || rc=$?
  [ "$rc" != 0 ] || fail "$what: status 0"
  [ ! -e "$work/pid" ] || fail "$what: a server started"
  [ -e "$work/oltp/build/run/marker" ] || fail "$what: the data is gone"
}
refused "no rounds" ROUNDS=0 pg
refused "rounds of no number" ROUNDS=typo pg
refused "no clients" CLIENTS=" " pg
refused "clients of no number" CLIENTS="1 typo" pg
refused "no such system" ROUNDS=1 typo
# 7.
echo load > "$work/pause"
launch "$good"
soon test -s "$work/client" || fail "the load does not start"
server=$(cat "$work/pid")
refused "a second run" PORT=54999 CLIENTS=1 ROUNDS=1 pg
grep -q "another run" "$work/out" || fail "a second run: no reason given"
echo "$server" > "$work/pid"
rm "$work/pause"
finish
[ "$rc" = 0 ] || fail "the first of two runs: status $rc"
# 8.
for at in load 5; do
  echo "$at" > "$work/pause"
  launch "$good"
  reached() {
    [ -s "$work/client" ] || return 1
    [ "$at" = load ] || [ "$(cat "$work/n")" = "$at" ]
  }
  soon reached || fail "SIGTERM at $at: not reached"
  kill -TERM "$driver"
  finish
  [ "$rc" = 143 ] || fail "SIGTERM at $at: status $rc"
  gone "$(cat "$work/client")" || fail "SIGTERM at $at: pgbench is left"
  rm "$work/pause"
done
echo "run_fails: PASSED"
