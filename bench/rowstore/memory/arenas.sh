#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# arenas.sh -- does a limit on malloc's arenas cost speed (issue 1.85)?
#
#   make -C dg release -j4 && bench/rowstore/memory/arenas.sh
#
# The method is ../run.sh's, for pgbench's built-in scripts on digres alone.
# SETTINGS ("0 2 4") are the limits to compare, 0 for glibc's default.
# CLIENTS (64), ROUNDS (3), SECS (60), WARM (15), SCALE (100),
# SHARED_BUFFERS (4GB) and WORKLOADS change the run.
#
# 1. Load pgbench's tables, start the server again so that its log files are
#    flushed, and keep the data directory as the base.
# 2. For each round, script and setting: copy the base if the script writes,
#    start the server with the setting, warm it, run pgbench, read the
#    server's PSS, and append a line to ../build/memory/arenas/results.tsv.
#    Each round starts with another setting, so that drift falls on all.
# 3. Print the median of the rounds.
set -euo pipefail
cd "$(dirname "$0")"
root=$(cd ../../.. && pwd)
digres=${DIGRES:-$root/dg/build/digres-release}
pgbin=$root/ext/pg18.6/install/bin
read -ra settings <<< "${SETTINGS:-0 2 4}"
work=$(cd .. && pwd)/build/memory/arenas
if "$digres" --build | grep -E '^(digres|sq|sm) ' | grep -qv NDEBUG; then
  echo "arenas: $digres is not a release build" >&2
  exit 1
fi
rm -rf "$work"
mkdir -p "$work/log"
sock=$(mktemp -d /tmp/mema.XXXXXX) # a socket's path must be short
export PGHOST=$sock PGPORT=5545 PGDATABASE=postgres TMPDIR=$work
server=

# Start the server on directory $1 with $2 arenas at most, and wait until it
# answers. Only the server gets the limit: pgbench runs with the default.
start() {
  local limit=()
  [ "$2" = 0 ] || limit=(MALLOC_ARENA_MAX="$2")
  env -u MALLOC_ARENA_MAX "${limit[@]}" "$digres" -D "$1" -k "$sock" \
    -p $PGPORT -c listen_addresses= -c max_connections=100 \
    -c shared_buffers="${SHARED_BUFFERS:-4GB}" >> "$work/log/server.log" 2>&1 &
  server=$!
  for _ in $(seq 1200); do
    "$pgbin/pg_isready" -q && return 0
    kill -0 "$server" 2> /dev/null || break
    sleep 0.5
  done
  echo "arenas: the server did not start; see $work/log/server.log" >&2
  exit 1
}

# Stop the server, if one runs.
stop() {
  [ -n "$server" ] || return 0
  kill -INT "$server" 2> /dev/null || true
  wait "$server" || true
  server=
}
trap 'stop; rm -rf "$sock" "$work"/base "$work"/data "$work"/tx' EXIT
trap 'exit 1' INT TERM

# Run pgbench script $1 for $2 seconds; the other arguments go to pgbench.
bench() {
  local script=$1 secs=$2
  shift 2
  "$pgbin/pgbench" -M prepared -b "$script" -c "${CLIENTS:-64}" -j 4 \
    -T "$secs" "$@"
}

# Measure pgbench script $1 with $2 arenas at most, in round $3.
measure() {
  local dir=$work/base rate=0.1 name=$1-a$2-r$3 pss
  if [ "$1" != select-only ]; then
    dir=$work/data
    rate=1
    rm -rf "$dir"
    cp -a "$work/base" "$dir"
  fi
  sync
  start "$dir" "$2"
  bench "$1" "${WARM:-15}" > "$work/log/$name.warm" 2>&1
  rm -rf "$work/tx"
  mkdir "$work/tx"
  bench "$1" "${SECS:-60}" -l --log-prefix="$work/tx/tx" \
    --sampling-rate=$rate > "$work/log/$name.log" 2>&1
  pss=$(awk '/^Pss:/ { print $2 }' "/proc/$server/smaps_rollup")
  stop
  python3 -I - "$work" "$name" "$1" "$2" "$3" "$pss" << 'PY' |
import glob, re, sys

work, name, script, arenas, r, pss = sys.argv[1:]
text = open(f"{work}/log/{name}.log").read()
tps = float(re.search(r"^tps = ([0-9.]+)", text, re.M)[1])
if int(re.search(r"failed transactions: (\d+)", text)[1]):
    sys.exit("arenas: failed transactions in " + name)
# The third field of a line of the transaction log is its latency, in us.
lat = sorted(int(l.split()[2]) for f in glob.glob(work + "/tx/*") for l in open(f))
print(script, arenas, r, round(tps), lat[len(lat) // 2] / 1000,
      lat[len(lat) * 99 // 100] / 1000, int(pss) // 1024, sep="\t")
PY
    tee -a "$work/results.tsv"
}

# 1.
"$digres" --init "$work/base" > "$work/log/init.log" 2>&1
start "$work/base" 0
"$pgbin/pgbench" -i -q -I dtGvp -s "${SCALE:-100}" > "$work/log/load.log" 2>&1
"$pgbin/psql" -X -q -c checkpoint
stop
start "$work/base" 0
sleep 15 # RocksDB deletes the load's log files
stop

# 2.
for r in $(seq "${ROUNDS:-3}"); do
  for w in ${WORKLOADS:-tpcb-like simple-update select-only}; do
    for i in "${!settings[@]}"; do
      measure "$w" "${settings[(i + r - 1) % ${#settings[@]}]}" "$r"
    done
  done
done

# 3.
python3 -I - "$work/results.tsv" << 'PY'
import collections, statistics, sys

runs = collections.defaultdict(list)
for line in open(sys.argv[1]):
    script, arenas, _, *figures = line.split("\t")
    runs[script, int(arenas)].append([float(x) for x in figures])
print("\n| Script | Arenas | tps, median (range) | p50 ms | p99 ms | PSS MB |")
print("|---|--:|--:|--:|--:|--:|")
for (script, arenas), rows in runs.items():
    tps, p50, p99, pss = zip(*rows)
    m = statistics.median
    print(f"| {script} | {arenas or 'default'} | {m(tps):.0f} ({min(tps):.0f} to "
          f"{max(tps):.0f}) | {m(p50):.2f} | {m(p99):.2f} | {m(pss):.0f} |")
PY
