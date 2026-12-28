#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# run.sh -- pgbench's tpcb-like, simple-update and select-only on
# PostgreSQL 18 and digres, and a table of the results.
#
#   bench/suites/oltp/run.sh          PostgreSQL 18, then digres, and the ratio
#   bench/suites/oltp/run.sh pg|dg    one, for a look
#
# Each system gets its own data directory under build/, loaded by
# "pgbench -i" at SCALE (10). Each script runs prepared, with each
# of CLIENTS (1 16) clients, SECONDS (10) a run, ROUNDS (3) rounds;
# the median of the rounds is reported. A run that fails ends the
# script, with no table. PostgreSQL is PG18 (default
# ../../build/pg18, else ../../../ext/pg18.6/install), checked to run
# without assertions; digres is ../../../dg/build/digres-release, checked
# to be a release build ("make -C dg release").
cd "$(dirname "$0")" || exit 1
set -u
work=$PWD/build/run
digres=${DIGRES:-$PWD/../../../dg/build/digres-release}
if [ -n "${PG18:-}" ]; then
  pg18=$PG18
elif [ -x "$PWD/../../build/pg18/bin/postgres" ]; then
  pg18=$PWD/../../build/pg18
else
  pg18=$PWD/../../../ext/pg18.6/install
fi
psql=$pg18/bin/psql
pgbench=$pg18/bin/pgbench
scale=${SCALE:-10}
secs=${SECONDS_PER_RUN:-10}
rounds=${ROUNDS:-3}
clients=${CLIENTS:-"1 16"}
port=${PORT:-54483}
which=${1:-both}
scripts="tpcb-like simple-update select-only"

# The settings, before anything is removed or started.
case $which in
both) systems="pg dg" ;;
pg | dg) systems=$which ;;
*)
  echo "usage: bench/suites/oltp/run.sh [pg|dg]" >&2
  exit 2
  ;;
esac
# No round or no client would give an empty table.
if ! [[ $rounds =~ ^[1-9][0-9]*$ ]]; then
  echo "run: ROUNDS is not a positive integer: '$rounds'" >&2
  exit 2
fi
if ! [[ $clients =~ ^\ *[1-9][0-9]*(\ +[1-9][0-9]*)*\ *$ ]]; then
  echo "run: CLIENTS is not a list of positive integers: '$clients'" >&2
  exit 2
fi

# Only optimized builds are measured: digres without assertions, and
# RocksDB its own static build.
if [ "$which" != pg ] &&
  { [ "$("$digres" --build | grep -vc NDEBUG)" != 0 ] ||
    ! "$digres" --build | grep -q '^RocksDB .*, static,'; }; then
  echo "run: $digres is not a release build; see bench.old/CODE.md"
  "$digres" --build
  exit 1
fi

# One run at a time: another would share the work directory, and slow this
# one. The lock is held until this script and its server have ended.
mkdir -p build
exec 9> build/lock
if ! flock -n 9; then
  echo "run: another run, or a server it left, uses $work" >&2
  exit 1
fi

# However the script ends, stop what it runs and remove its sockets.
server=
client=
sock=
cleanup() {
  trap '' HUP INT TERM
  if [ -n "$client" ]; then
    kill -TERM "$client" 2> /dev/null
    wait "$client" 2> /dev/null
  fi
  stop
  [ -z "$sock" ] || rm -rf "$sock"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

rm -rf "$work"
mkdir -p "$work"
# A socket path over 107 bytes cannot be bound: a short directory for it.
sock=$(mktemp -d /tmp/oltp.XXXX)

# Make system $1's data directory, start its server and wait until it
# is ready.
start() {
  local sys=$1 data=$work/$1
  if [ "$sys" = pg ]; then
    "$pg18/bin/initdb" -D "$data" -A trust --no-sync > "$work/$sys.initdb" \
      2>&1 || { echo "run: initdb failed; see $work/$sys.initdb"; exit 1; }
    printf "shared_buffers = 1GB\njit = off\nautovacuum = off\n%s\n" \
      "max_parallel_workers_per_gather = 0" >> "$data/postgresql.conf"
    "$pg18/bin/postgres" -D "$data" -k "$sock" -p "$port" -c \
      listen_addresses= > "$work/$sys.log" 2>&1 &
  else
    "$digres" --init "$data" > "$work/$sys.initdb" 2>&1 ||
      { echo "run: initdb failed; see $work/$sys.initdb"; exit 1; }
    printf "shared_buffers = 1GB\nlisten_addresses = ''\n" \
      >> "$data/postgresql.conf"
    "$digres" -D "$data" -k "$sock" -p "$port" > "$work/$sys.log" 2>&1 &
  fi
  server=$!
  for _ in $(seq 600); do
    grep -q "ready to accept" "$work/$sys.log" && return
    sleep 0.1
  done
  echo "run: the $sys server did not start; see $work/$sys.log"
  exit 1
}

# Stop the server start() started, if one runs, and wait for it.
stop() {
  [ -n "$server" ] || return 0
  kill -INT "$server" 2> /dev/null
  wait "$server" 2> /dev/null
  server=
}

# Run pgbench on the server with the arguments after $1, its output to the
# log $1, and give its status. It runs in the background: bash holds a
# signal back until a foreground command ends, but not from a wait.
bench() {
  local log=$1 rc
  shift
  "$pgbench" -h "$sock" -p "$port" "$@" postgres > "$log" 2>&1 &
  client=$!
  wait "$client"
  rc=$?
  client=
  return "$rc"
}

# One run: $1 clients, built-in script $2, pgbench's output to the log $3,
# and its transactions a second into tps. Fails if pgbench does, as it does
# with a tps when some of its clients abort, or if it gives no tps.
run() {
  bench "$3" -n -M prepared -T "$secs" -c "$1" -j "$(($1 < 4 ? $1 : 4))" \
    -b "$2" || return 1
  tps=$(sed -n 's/^tps = \([0-9.]*\).*/\1/p' "$3")
  [ -n "$tps" ]
}

# Load system $1 and run every script on it, into $work/$1.runs. A run
# that fails ends the script.
measure() {
  local log tps
  start "$1"
  # PostgreSQL measured without its assertions.
  if [ "$1" = pg ] && [ "$("$psql" -X -A -t -h "$sock" -p "$port" \
    -d postgres -c 'show debug_assertions')" != off ]; then
    echo "run: PostgreSQL runs with assertions; see bench.old/CODE.md"
    exit 1
  fi
  # Create and load pgbench's four tables with server-side generation:
  # digres refuses the COPY FREEZE of the client-side load.
  bench "$work/$1.load" -i -I dtGvp -s "$scale" ||
    { echo "run: pgbench -i failed on $1; see $work/$1.load"; exit 1; }
  for round in $(seq "$rounds"); do
    for c in $clients; do
      for st in $scripts; do
        log=$work/$1.$st.c$c.round$round.log
        run "$c" "$st" "$log" || {
          echo "run: $st failed on $1 with $c clients, round $round;" \
            "see $log" >&2
          exit 1
        }
        echo "$round $st $c $tps"
      done
    done
  done > "$work/$1.runs"
  stop
}

for sys in $systems; do
  measure "$sys"
done

# The report: the median tps of each script and clients, for each
# system, and with both, digres's tps over PostgreSQL's.
python3 - "$work" "$scripts" $systems << 'PY'
import statistics, sys
work, scripts, systems = sys.argv[1], sys.argv[2].split(), sys.argv[3:]
tps = {}
clients = []
for sys_ in systems:
    runs = {}
    for line in open('%s/%s.runs' % (work, sys_)):
        f = line.split()
        if len(f) == 4:
            runs.setdefault((f[1], f[2]), []).append(float(f[3]))
            if f[2] not in clients:
                clients.append(f[2])
    tps[sys_] = {k: statistics.median(v) for k, v in runs.items()}
names = {'pg': 'PostgreSQL 18', 'dg': 'digres'}
print('%-14s' % 'median tps' + ''.join(
    ' %9s' % ('%s c=%s' % (s, c)) for c in clients for s in systems) +
    (''.join(' %7s' % ('c=' + c) for c in clients) if len(systems) == 2
     else ''))
for st in scripts:
    row = '%-14s' % st
    for c in clients:
        for s in systems:
            row += ' %9.0f' % tps[s].get((st, c), float('nan'))
    if len(systems) == 2:
        for c in clients:
            d, p = tps['dg'].get((st, c)), tps['pg'].get((st, c))
            row += ' %7.2f' % (d / p if d and p else float('nan'))
    print(row)
if len(systems) == 2:
    print('\n(the last columns: digres tps / PostgreSQL tps)')
PY
