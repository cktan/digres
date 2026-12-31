#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# run.sh -- sample the memory of a digres server each second while
# pgbench runs on row store tables, and draw it: does it level off?
#
#   make -C dg release -j4 && bench/rowstore/memory/run.sh MODE
#
#   tpcb      pgbench's tpcb-like script, CLIENTS (8) connections that stay
#   select1   a loop on one client: connect, "select 1", disconnect
#   read-pk   the same loop, reading one row by the primary key
#
# SECS (600), SCALE (10), SHARED_BUFFERS (256MB), CLIENTS and DIGRES
# (dg/build/digres-release) change the run. The buffer pool is small, so
# that it is full early, and what grows later stands out.
#
# ../build/memory/MODE has samples.csv, pgbench.log, server.log, and two
# graphs that graph.py draws: memory.svg, and counts.svg, the open file
# descriptors and the threads. Each run adds its line to history.tsv here,
# to compare with later runs.
# 1. Make a data directory, and start the server.
# 2. Load pgbench's tables, and check that they are row store tables.
# 3. Start the server again, so that the load's memory is not counted.
# 4. Sample it, from before the first connection to 10 s after the last.
# 5. Stop the server, draw the graphs, and add the line to history.tsv.
set -euo pipefail
cd "$(dirname "$0")"
root=$(cd ../../.. && pwd)
mode=${1:-}
secs=${SECS:-600}
digres=${DIGRES:-$root/dg/build/digres-release}
pgbin=$root/ext/pg18.6/install/bin
work=$(cd .. && pwd)/build/memory/$mode
case $mode in
  tpcb) load=(-b tpcb-like -c "${CLIENTS:-8}" -j 2) ;;
  select1) load=(-f "$work/select1.sql" -C -c 1) ;;
  read-pk) load=(-b select-only -C -c 1) ;;
  *) echo "usage: memory/run.sh tpcb|select1|read-pk" >&2; exit 2 ;;
esac
if "$digres" --build | grep -E '^(digres|sq|sm) ' | grep -qv NDEBUG; then
  echo "memory: $digres is not a release build" >&2
  exit 1
fi
rm -rf "$work"
mkdir -p "$work"
echo 'select 1;' > "$work/select1.sql"
# A socket's path must be short.
sock=$(mktemp -d /tmp/memg.XXXXXX)
export PGHOST=$sock PGPORT=5543 PGDATABASE=postgres TMPDIR=$work
server= sampler=
# Stop what this script started, and remove the data, on any exit.
cleanup() {
  [ -z "$sampler" ] || kill "$sampler" 2> /dev/null || true
  stop
  rm -rf "$sock" "$work/data"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

# Start the server, and wait until it answers.
start() {
  "$digres" -D "$work/data" -k "$sock" -p $PGPORT -c listen_addresses= \
    -c shared_buffers="${SHARED_BUFFERS:-256MB}" >> "$work/server.log" 2>&1 &
  server=$!
  for _ in $(seq 300); do
    "$pgbin/pg_isready" -q && return 0
    sleep 0.1
  done
  echo "memory: the server did not start; see $work/server.log" >&2
  exit 1
}

# Stop the server, if one runs.
stop() {
  [ -n "$server" ] || return 0
  kill -INT "$server" 2> /dev/null || true
  wait "$server" || true
  server=
}

# Add a line to samples.csv each second: the seconds, and in KB the PSS,
# its anonymous part (heap, buffer pool, stacks) and its file part; then
# the threads and the open files.
sample() {
  echo "t,pss_kb,anon_kb,file_kb,threads,fds" > "$work/samples.csv"
  local t0=$EPOCHREALTIME
  while [ -r "/proc/$server/smaps_rollup" ]; do
    awk -v t0="$t0" -v t="$EPOCHREALTIME" \
      -v fds="$(ls "/proc/$server/fd" | wc -l)" '
      /^Pss:/ { pss = $2 } /^Pss_Anon:/ { anon = $2 }
      /^Pss_File:/ { file = $2 } /^Threads:/ { thr = $2 }
      END { printf "%.1f,%d,%d,%d,%d,%d\n", t - t0, pss, anon, file, thr, fds }
    ' "/proc/$server/smaps_rollup" "/proc/$server/status" \
      >> "$work/samples.csv" || true
    sleep 1
  done
}

# Fail unless each table named is a row store table: a SERIALIZABLE
# transaction refuses a column store one.
row_store() {
  local t
  for t in "$@"; do
    "$pgbin/psql" -X -q -v ON_ERROR_STOP=1 -o /dev/null -c "begin
      isolation level serializable; select * from $t limit 1; commit" || {
      echo "memory: $t is not a row store table" >&2
      exit 1
    }
  done
}

# 1.
"$digres" --init "$work/data" > "$work/init.log" 2>&1
start
# 2. -I G makes the rows in the server: digres refuses COPY FREEZE.
"$pgbin/pgbench" -i -q -I dtGvp -s "${SCALE:-10}" > "$work/load.log" 2>&1
row_store pgbench_accounts pgbench_branches pgbench_history \
  pgbench_tellers
# 3.
stop
start
# 4.
sample &
sampler=$!
sleep 5
"$pgbin/pgbench" -n -M simple "${load[@]}" -T "$secs" -P 10 \
  > "$work/pgbench.log" 2>&1
sleep 10
# 5.
kill "$sampler"
sampler=
stop
grep -E "^number of (failed )?transactions|^tps" "$work/pgbench.log"
commit=$(git rev-parse --short=10 HEAD)
[ -z "$(git -C "$root" status --porcelain -uno |
  grep -v 'memory/history.tsv$')" ] || commit+=+
printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t' "$(date +%F)" "$commit" \
  "$(uname -m)-$(nproc)cpu" "$mode" "$secs" "${SCALE:-10}" \
  "${SHARED_BUFFERS:-256MB}" \
  "$(awk '/^tps/ { printf "%.0f", $3 }' "$work/pgbench.log")" > "$work/line"
python3 graph.py "$work" "${TITLE:-digres, $mode}"
cat "$work/line" >> history.tsv
