#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# floors.sh -- does digres leak under tpcb-like? run.sh's curve cannot say:
# memtables fill and empty, and malloc keeps the pages that are freed. This
# script compares the memory in use at rest, after each round of load.
#
#   make -C dg release -j4 && bench/rowstore/memory/floors.sh
#
# ROUNDS (12) and SECS (180, of a round), SCALE (10), SHARED_BUFFERS
# (256MB), CLIENTS (8) and DIGRES (dg/build/digres-release) change the run.
# MALLOC_ARENA_MAX=2 in the environment shows what malloc's arenas cost.
# A leak is a "live" that rises with the transactions. One high line alone
# is not: a compaction can be running.
#
# 1. Make a data directory with pgbench's tables, and start the server with
#    live.c preloaded.
# 2. Run tpcb-like for a round.
# 3. CHECKPOINT, which flushes each memtable, then print the memory in use
#    (live), the PSS, the rest of the anonymous memory (free pages that
#    malloc keeps, most of what grows), the threads, the open files and the
#    .sst files on disk.
# 4. Go to 2 for each round.
set -euo pipefail
cd "$(dirname "$0")"
root=$(cd ../../.. && pwd)
digres=${DIGRES:-$root/dg/build/digres-release}
pgbin=$root/ext/pg18.6/install/bin
work=$(cd .. && pwd)/build/memory/floors
rm -rf "$work"
mkdir -p "$work"
sock=$(mktemp -d /tmp/memf.XXXXXX) # a socket's path must be short
export PGHOST=$sock PGPORT=5544 PGDATABASE=postgres TMPDIR=$work
server=

# Start the server, and wait until it answers.
start() {
  LIVE=$work/live LD_PRELOAD=$work/live.so "$digres" -D "$work/data" \
    -k "$sock" -p $PGPORT -c listen_addresses= \
    -c shared_buffers="${SHARED_BUFFERS:-256MB}" >> "$work/server.log" 2>&1 &
  server=$!
  for _ in $(seq 300); do
    "$pgbin/pg_isready" -q && return 0
    sleep 0.1
  done
  echo "floors: the server did not start; see $work/server.log" >&2
  exit 1
}

# Stop the server, if one runs.
stop() {
  [ -n "$server" ] || return 0
  kill -INT "$server" 2> /dev/null || true
  wait "$server" || true
  server=
}
trap 'stop; rm -rf "$sock" "$work/data"' EXIT
trap 'exit 1' INT TERM

# Print a line: the memory after $1 transactions.
floor() {
  "$pgbin/psql" -X -q -c checkpoint
  sleep 3
  rm -f "$work/live"
  touch "$work/live.ask"
  while [ -e "$work/live.ask" ]; do sleep 0.2; done
  python3 - "$1" "$server" "$work" <<'PY'
import glob, os, sys

n, pid, work = sys.argv[1:]
live, used = (int(x) // 1024 for x in open(work + "/live").read().split())
# Anonymous memory that no caller holds in malloc's arenas: free pages that
# malloc keeps, and the buffer pool, the block cache's table and the stacks,
# which do not grow once the caches are full.
pss = rest = 0
for line in open(f"/proc/{pid}/smaps_rollup"):
    if line.startswith("Pss:"):
        pss = int(line.split()[1])
    elif line.startswith("Anonymous:"):
        rest = int(line.split()[1]) - used
sst = len(glob.glob(work + "/data/**/*.sst", recursive=True))
print("|", " | ".join(map(str, (
    n, live, pss, rest,
    len(os.listdir(f"/proc/{pid}/task")), len(os.listdir(f"/proc/{pid}/fd")),
    sst))), "|", flush=True)
PY
}

# 1.
cc -shared -fPIC -O1 -Wall -o "$work/live.so" live.c
"$digres" --init "$work/data" > "$work/init.log" 2>&1
start
"$pgbin/pgbench" -i -q -I dtGvp -s "${SCALE:-10}" > "$work/load.log" 2>&1
stop
start
echo "| transactions | live KB | PSS KB | rest KB | threads | files | .sst |"
echo "|--:|--:|--:|--:|--:|--:|--:|"
n=0
floor $n
for _ in $(seq "${ROUNDS:-12}"); do
  # 2.
  "$pgbin/pgbench" -n -b tpcb-like -c "${CLIENTS:-8}" -j 2 -T "${SECS:-180}" \
    > "$work/pgbench.log" 2>&1
  n=$((n + $(awk '/actually processed/ { print $NF }' "$work/pgbench.log")))
  # 3.
  floor $n
done
