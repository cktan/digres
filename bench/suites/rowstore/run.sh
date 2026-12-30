#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# run.sh -- the row store benchmark: single-row OLTP statements on
# digres and PostgreSQL 18, with durable commits. See README.md.
#
#   make -C dg release -j4 && bench/suites/rowstore/run.sh
#
# A group is a set of tables and indexes: pk and idx3 hold the table t,
# and pgbench holds the tables of "pgbench -i", for its built-in
# scripts. For each group:
#   1. Load one instance of each system, and keep it as the base.
#   2. For each round, workload, client count and system: copy the
#      base if the workload writes, start the server, warm it, run
#      pgbench, stop the server, and append a line to results.tsv.
# The systems alternate, so that drift of the machine falls on both.
# ROWS (10000000), CLIENTS ("1 16 64"), ROUNDS (3), SECS (60),
# WARM (15), INDEXES ("pk idx3 pgbench"), SYSTEMS ("dg pg"), WORKLOADS
# (all), SCALE (pgbench's, ROWS / 100000), SHARED_BUFFERS (4GB) and OUT
# (build/run) change the run.
set -euo pipefail
cd "$(dirname "$0")"
here=$PWD
root=$(cd ../../.. && pwd)

rows=${ROWS:-10000000}
clients=${CLIENTS:-1 16 64}
rounds=${ROUNDS:-3}
secs=${SECS:-60}
warm=${WARM:-15}
groups=${INDEXES:-pk idx3 pgbench}
systems=${SYSTEMS:-dg pg}
sb=${SHARED_BUFFERS:-4GB}
scale=${SCALE:-$((rows >= 100000 ? rows / 100000 : 1))}
work=${OUT:-$here/build/run}
digres=$root/dg/build/digres-release
pgbin=${PGBIN:-$root/ext/pg18.6/install/bin}
port=54495
db=postgres
pid=

# Refuse a digres with assertions: its numbers measure them.
if "$digres" --build | grep -E '^(digres|sq|sm) ' | grep -qv NDEBUG; then
  echo "rowstore: $digres is not a release build" >&2
  exit 1
fi

mkdir -p "$work" "$here/build"
# One run at a time, whatever its OUT: a second would share the port.
exec 9> "$here/build/lock"
flock -n 9 || { echo "rowstore: another run is going on" >&2; exit 1; }
rm -rf "$work"/dg-* "$work"/pg-* "$work/log" "$work/plans"
mkdir -p "$work/log" "$work/plans"
: > "$work/results.tsv"
sock=$(mktemp -d /tmp/rowb.XXXXXX) # short path for the socket
export PGHOST=$sock PGPORT=$port TMPDIR=$work

# Stop the server this script started, if one runs.
stop() {
  [ -n "$pid" ] || return 0
  kill -INT "$pid" 2> /dev/null || true # fast shutdown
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
  local bin=$digres extra=() i
  if [ "$1" = pg ]; then
    bin=$pgbin/postgres
    # PostgreSQL syncs each commit and does not reuse or zero-fill
    # its WAL files.
    extra=(-c fsync=on -c synchronous_commit=on -c full_page_writes=on
      -c wal_init_zero=off -c wal_recycle=off -c max_wal_size=4GB)
  fi
  "$bin" -D "$2" -k "$sock" -p "$port" -c listen_addresses= \
    -c shared_buffers="$sb" -c max_connections=100 "${extra[@]}" \
    >> "$work/log/$1-server.log" 2>&1 &
  pid=$!
  for i in $(seq 1200); do
    "$pgbin/pg_isready" -q && return 0
    kill -0 "$pid" 2> /dev/null || break
    sleep 0.5
  done
  echo "rowstore: the $1 server did not start" >&2
  exit 1
}

# Run SQL on the running server, stopping at the first error.
sql() {
  "$pgbin/psql" -X -q -v ON_ERROR_STOP=1 -d "$db" -At "$@"
}

# Make the base instance of system $1 for index group $2.
load() {
  local sys=$1 group=$2 dir=$work/$1-base-$2
  echo "rowstore: load $sys $group"
  if [ "$sys" = dg ]; then
    "$digres" --init "$dir" > "$work/log/$sys-init-$group.log" 2>&1
  else
    "$pgbin/initdb" -D "$dir" -A trust > "$work/log/$sys-init-$group.log" 2>&1
  fi
  start "$sys" "$dir"
  if [ "$group" = pgbench ]; then
    load_pgbench > "$work/log/$sys-load-$group.log" 2>&1
  else
    load_t "$group"
  fi
  sql -c checkpoint
  stop
  settle "$sys" "$dir"
  echo "rowstore: $sys $group base is $(du -sh "$dir" | cut -f1)"
}

# Make pgbench's tables on the running server. The rows are made in the
# server (-I G): digres refuses the COPY FREEZE of the default steps.
load_pgbench() {
  "$pgbin/pgbench" -i -I dtGvp -s "$scale" "$db"
  sql -c "select count(*) from pgbench_accounts" |
    grep -qx "$((scale * 100000))"
}

# Make the table t of index group $1 on the running server.
load_t() {
  local group=$1 step=1000000 lo hi k
  sql -c "create table t (id int8 primary key, k1 int8, k2 int8,
          k3 int8, n int8, filler text)" -c "create sequence t_id start $((rows + 1))"
  # k1 is a permutation of 1..rows: a lookup by k1 finds one row.
  for ((lo = 1; lo <= rows; lo += step)); do
    hi=$((lo + step - 1))
    ((hi > rows)) && hi=$rows
    sql -c "insert into t select g, (g * 7919) % $rows + 1,
            (g * 104729) % $rows + 1, g % 1000, 0,
            left(md5(g || 'a') || md5(g || 'b') || md5(g || 'c') ||
                 md5(g || 'd'), 100)
            from generate_series($lo::int8, $hi) g"
  done
  if [ "$group" = idx3 ]; then
    for k in k1 k2 k3; do sql -c "create index t_$k on t ($k)"; done
  fi
  sql -c "vacuum analyze t"
  sql -c "select count(*) from t" | grep -qx "$rows"
}

# Settle the base of system $1 on data directory $2, so that no run
# pays for the load's unfinished writes.
# 1. Start the server again: digres then recovers, which flushes its
#    memtables and lets RocksDB delete the load's log files.
# 2. Wait until the device takes under 1 MB in 15 s.
# 3. Stop the server.
settle() {
  local s0 s1 i
  start "$1" "$2"
  for i in $(seq 80); do
    s0=$(sectors)
    sleep 15
    s1=$(sectors)
    ((s1 - s0 < 2048)) && break
  done
  stop
}

# Save the plan of each workload of group $2 on system $1.
plans() {
  local sys=$1 group=$2 w q
  start "$sys" "$work/$sys-base-$group"
  for w in $(workloads "$group"); do
    case $w in
    insert) continue ;;
    update) q="update t set n = n + 1 where id = 4242" ;;
    update-key) q="update t set k1 = 17 where id = 4242" ;;
    read-pk) q="select id, k1, k2, k3, n, filler from t where id = 4242" ;;
    read-sk) q="select id, k1, k2, k3, n, filler from t where k1 = 4242" ;;
    read-range) q="select count(*), sum(n), sum(length(filler)) from t
                   where k1 between 4242 and 4341" ;;
    read-ionly) q="select count(*) from t where k1 between 4242 and 4341" ;;
    tpcb-like) q="update pgbench_branches set bbalance = bbalance + 1
                  where bid = 1" ;;
    simple-update) q="update pgbench_accounts set abalance = abalance + 1
                      where aid = 4242" ;;
    select-only) q="select abalance from pgbench_accounts where aid = 4242" ;;
    esac
    { echo "== $sys $group $w"; sql -c "explain (costs off) $q"; } \
      >> "$work/plans/$group.txt"
  done
  stop
}

# Print the workloads of group $1, or those of WORKLOADS it has.
workloads() {
  local all="insert update" w
  [ "$1" = idx3 ] &&
    all="insert update update-key read-pk read-sk read-range read-ionly"
  [ "$1" = pgbench ] && all="tpcb-like simple-update select-only"
  for w in $all; do
    [[ " ${WORKLOADS:-$all} " == *" $w "* ]] && echo "$w"
  done
  return 0
}

# Print the sectors written to the data's device, 512 bytes each.
sectors() {
  awk '{print $7}' "/sys/dev/block/$(mountpoint -d \
    "$(df --output=target "$work" | tail -1)")/stat"
}

# Run workload $2 of group $1 with $3 clients on system $4, round $5.
measure() {
  local group=$1 w=$2 c=$3 sys=$4 r=$5
  local base=$work/$4-base-$1 dir j s0 s1 rate=1
  local name=$1-$2-c$3-$4-r$5
  dir=$base
  case $w in
  insert | update* | tpcb-like | simple-update)
    dir=$work/$sys-run
    rm -rf "$dir"
    cp -a "$base" "$dir"
    ;;
  *) rate=0.1 ;; # log a tenth of the reads: there are millions
  esac
  j=$((c < 4 ? c : 4))
  # A built-in script runs with pgbench's startup vacuum, as the stock
  # command does. The others have no tables for it to vacuum.
  local script=(-n -f "$here/one-table/$w.sql")
  [ "$group" != pgbench ] || script=(-b "$w")
  sync
  start "$sys" "$dir"
  "$pgbin/pgbench" -M prepared -c "$c" -j "$j" -T "$warm" \
    -D rows="$rows" "${script[@]}" "$db" > "$work/log/$name.warm" 2>&1 ||
    { echo "rowstore: warm-up failed; see $work/log/$name.warm" >&2; exit 1; }
  rm -rf "$work/txlog" && mkdir "$work/txlog"
  s0=$(sectors)
  "$pgbin/pgbench" -M prepared -c "$c" -j "$j" -T "$secs" \
    -D rows="$rows" -l --log-prefix="$work/txlog/tx" \
    --sampling-rate="$rate" "${script[@]}" "$db" \
    > "$work/log/$name.log" 2>&1 ||
    { echo "rowstore: run failed; see $work/log/$name.log" >&2; exit 1; }
  s1=$(sectors)
  stop
  [ "$dir" = "$base" ] || rm -rf "$dir"
  python3 -I - "$work/log/$name.log" "$work/txlog" "$((s1 - s0))" \
    "$group" "$w" "$c" "$sys" "$r" >> "$work/results.tsv" << 'PY'
import glob, re, sys
log, txdir, sectors, *label = sys.argv[1:]
text = open(log).read()
tps = float(re.search(r'^tps = ([0-9.]+)', text, re.M).group(1))
txns = int(re.search(r'actually processed: (\d+)', text).group(1))
failed = re.search(r'number of failed transactions: (\d+)', text)
if failed and int(failed.group(1)):
    sys.exit('rowstore: failed transactions in ' + log)
# The third field of a line of the transaction log is its latency, us.
lat = sorted(int(line.split()[2])
             for f in glob.glob(txdir + '/tx*') for line in open(f))
p50 = lat[len(lat) // 2] / 1000
p99 = lat[len(lat) * 99 // 100] / 1000
kb = int(sectors) * 512 / 1024 / txns
print(*label, '%.0f' % tps, '%.3f' % p50, '%.3f' % p99, '%.2f' % kb,
      sep='\t')
PY
  echo "rowstore: $name $(tail -1 "$work/results.tsv" | cut -f6-9 | tr '\t' ' ')"
}

for group in $groups; do
  for sys in $systems; do
    load "$sys" "$group"
    plans "$sys" "$group"
  done
  df -h "$work" | tail -1
  for r in $(seq "$rounds"); do
    for w in $(workloads "$group"); do
      for c in $clients; do
        for sys in $systems; do
          measure "$group" "$w" "$c" "$sys" "$r"
        done
      done
    done
  done
  rm -rf "$work"/dg-* "$work"/pg-*
done
rm -rf "$work/txlog"
python3 -I "$here/report.py" "$work/results.tsv" | tee "$work/report.md"
