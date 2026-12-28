#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# pgbench-tpcb.sh -- pgbench's tpcb-like script on digres's row
# store and on PostgreSQL 18, with durable commits.
#
#   make -C dg release -j4 && bench/micro/pgbench-tpcb.sh
#
# It makes its own instances under build/tpcb and removes them at
# the end; the logs and results.tsv stay. For each scale:
#   1. Load one instance of each system with pgbench -i -I dtGvp: the
#      rows are made in the server, as digres refuses the COPY FREEZE
#      of the default steps.
#   2. For each repeat, and each system: start its server alone,
#      warm it, run each client count, check the balances, stop it.
# SCALES ("10 100"), CLIENTS ("1 4 16 64"), REPS (3), SECS (120),
# WARM (60) and SHARED_BUFFERS (4GB) change the run. SYSTEMS
# ("dg pg") picks the systems, and PG_OPTS adds options to
# PostgreSQL's server, such as "-c wal_init_zero=off".
set -euo pipefail
cd "$(dirname "$0")/.."

scales=${SCALES:-10 100}
clients=${CLIENTS:-1 4 16 64}
reps=${REPS:-3}
secs=${SECS:-120}
warm=${WARM:-60}
sb=${SHARED_BUFFERS:-4GB}
systems=${SYSTEMS:-dg pg}
read -ra pg_opts <<< "${PG_OPTS:-}"
pgbin=${PGBIN:-$PWD/../ext/pg18.6/install/bin}
digres=$PWD/../dg/build/digres-release
work=$PWD/build/tpcb
port=5499
db=postgres
mkdir -p "$work/log"
rm -f "$work"/log/*-server.log
sock=$(mktemp -d /tmp/tpcb.XXXXXX) # short path for the socket
export PGHOST=$sock PGPORT=$port TMPDIR=$work
pid=

# Stop the server this script started, if one runs.
stop() {
  [ -n "$pid" ] || return 0
  kill -INT "$pid" 2>/dev/null || true # fast shutdown
  wait "$pid" || true
  pid=
}

# Stop the server and remove the instances on any exit.
cleanup() {
  stop
  rm -rf "$sock" "$work"/dg-* "$work"/pg-*
}
trap cleanup EXIT
trap 'exit 1' INT TERM

# Start the server of system $1 (dg or pg) on data directory $2.
start() {
  local bin=$digres extra=()
  if [ "$1" = pg ]; then
    bin=$pgbin/postgres
    extra=(-c max_wal_size=8GB -c fsync=on -c synchronous_commit=on
      "${pg_opts[@]}")
  fi
  # Both get the same memory and keep commits durable: digres has no
  # setting to turn its commit sync off.
  "$bin" -D "$2" -k "$sock" -p "$port" -c listen_addresses= \
    -c shared_buffers="$sb" -c max_connections=100 "${extra[@]}" >> "$work/log/$1-server.log" 2>&1 &
  pid=$!
  local i
  for i in $(seq 240); do
    "$pgbin/pg_isready" -q && return 0
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.5
  done
  echo "tpcb: the $1 server did not start" >&2
  exit 1
}

# Run one query on the running server.
sql() {
  "$pgbin/psql" -X -q -v ON_ERROR_STOP=1 -d "$db" -Atc "$1"
}

# Run system $1 at scale $2, repeat $3, with $4 clients; record it.
measure() {
  local sys=$1 s=$2 rep=$3 c=$4
  local log=$work/log/$sys-s$s-c$c-r$rep j=$4 rc=0
  [ "$j" -le 4 ] || j=4
  rm -f "$log".lat.*
  timeout $((secs + 600)) "$pgbin/pgbench" -M prepared -c "$c" -j "$j" \
    -T "$secs" -l --sampling-rate=0.2 --log-prefix="$log.lat" "$db" \
    > "$log.log" 2>&1 || rc=$?
  local tps ms failed p99
  tps=$(sed -n 's/^tps = \([0-9.]*\) .*/\1/p' "$log.log")
  ms=$(sed -n 's/^latency average = \([0-9.]*\) ms.*/\1/p' "$log.log")
  failed=$(sed -n 's/^number of failed transactions: \([0-9]*\).*/\1/p' \
    "$log.log")
  # Column 3 of pgbench's log is a transaction's time in microseconds.
  p99=$(cat "$log".lat.* 2>/dev/null | awk '{print $3}' | sort -n |
    awk '{a[NR]=$1} END {if (NR) printf "%.2f", a[int(NR*0.99+0.999)]/1000}')
  rm -f "$log".lat.*
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$sys" "$s" "$c" "$rep" \
    "${tps:--}" "${ms:--}" "${p99:--}" "${failed:--}" "$rc" \
    | tee -a "$work/results.tsv"
}

printf 'sys\tscale\tclients\trep\ttps\tavg_ms\tp99_ms\tfailed\trc\n' \
  > "$work/results.tsv"
for s in $scales; do
  rm -rf "$work"/dg-* "$work"/pg-*
  for sys in $systems; do
    data=$work/$sys-data
    if [ $sys = dg ]; then
      echo pw > "$work/dg-pw"
      "$digres" --init --pwfile="$work/dg-pw" "$data" \
        > "$work/log/dg-init.log" 2>&1
    else
      "$pgbin/initdb" -D "$data" > "$work/log/pg-init.log" 2>&1
    fi
    export PGPASSWORD=pw
    start $sys "$data"
    echo "tpcb: $sys: loading scale $s"
    "$pgbin/pgbench" -i -I dtGvp -s "$s" "$db" > "$work/log/$sys-s$s-load.log" 2>&1
    echo "tpcb: $sys: scale $s size $(du -sm "$data" | cut -f1) MB"
    stop
  done
  for rep in $(seq "$reps"); do
    for sys in $systems; do
      start $sys "$work/$sys-data"
      [ $sys != pg ] || echo "tpcb: pg: wal_init_zero=$(sql 'show wal_init_zero')" \
        "wal_recycle=$(sql 'show wal_recycle')"
      "$pgbin/pgbench" -M prepared -c 4 -j 4 -T "$warm" "$db" \
        > "$work/log/$sys-s$s-warm-r$rep.log" 2>&1 || true
      for c in $clients; do
        measure $sys "$s" "$rep" "$c"
      done
      echo "tpcb: $sys: s$s r$rep balances (accounts|tellers|branches):" \
        "$(sql 'select (select sum(abalance) from pgbench_accounts),
          (select sum(tbalance) from pgbench_tellers),
          (select sum(bbalance) from pgbench_branches)')"
      echo "tpcb: $sys: s$s r$rep size $(du -sm "$work/$sys-data" | cut -f1) MB"
      stop
    done
  done
done
echo "tpcb: done"
