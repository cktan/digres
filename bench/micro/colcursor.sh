#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# colcursor.sh -- time scans of a column store table whose qual the row
# cursor can push into its filter (x < K) against the same qual it cannot
# (x + 0 < K), so each row is read and the executor tests it.
#
#   bench/micro/colcursor.sh
#
# It starts its own digres, the release build dg/build/digres-release, on
# port PORT (55440), with its data under build/colcursor-PORT. PGBIN is
# PostgreSQL 18's bin, for psql and pgbench (../ext/pg18.6/install/bin).
# SECONDS_PER (5) is the seconds of pgbench for each query: prepared, one
# client. It prints a table: the average latency in ms of each pair, and
# the ratio. The numbers are in README.md section 4. Runs on different
# ports run at once; a second run on the same port refuses to start. It
# exits 1, with pgbench's output, when a measurement fails, and exits 1
# when a load fails.
#
# 1. Start the release server on a data directory under build/.
# 2. Load 2,000,000 rows: x uniform (no row group is pruned by its
#    zonemap), y small, s low-cardinality text (a dictionary), t md5 text
#    (no dictionary).
# 3. For each pair of quals, run pgbench with each.
# 4. Print one row for each pair.
cd "$(dirname "$0")/.." || exit 1
root=$PWD/..
bin=${PGBIN:-$root/ext/pg18.6/install/bin}
port=${PORT:-55440}
work=$PWD/build/colcursor-$port
secs=${SECONDS_PER:-5}
mkdir -p build
# Hold a lock on the port for the whole run: a second run on the same port
# must not remove this run's data directory while its server runs.
exec 9> "$work.lock"
flock -n 9 || { echo "colcursor: a run on port $port is in progress" >&2; exit 1; }
rm -rf "$work"; mkdir -p "$work"
$root/dg/build/digres-release --init "$work/data" > "$work/init.log" 2>&1 || exit 1
$root/dg/build/digres-release -D "$work/data" -k "$work" -p $port > "$work/log" 2>&1 &
pid=$!
trap 'kill $pid 2>/dev/null' EXIT
for _ in $(seq 100); do grep -q 'ready to accept' "$work/log" && break; sleep 0.1; done
q() { "$bin/psql" -X -q -v ON_ERROR_STOP=1 -h "$work" -p $port -d postgres "$@"; }
# Refuse a debug build: its numbers measure its assertions.
if [ "$(q -Atc 'show debug_assertions')" != off ]; then
  echo "colcursor: the server has assertions on" >&2
  exit 1
fi
q <<'SQL'
create table cc (id int, x int, y int, s text, t text) with (storage = columnar);
insert into cc select g, (g::bigint * 2654435761 % 1000000)::int, g % 100,
  's' || (g % 50), md5(g::text) from generate_series(1, 2000000) g;
SQL
# A failed load leaves a table with missing rows: do not time it.
[ $? -eq 0 ] || { echo "colcursor: the load of cc failed" >&2; exit 1; }
# A table of rows in the delta store alone: fewer than a row group's.
q <<'SQL'
create table cd (id int, x int, y int) with (storage = columnar);
insert into cd select g, (g::bigint * 2654435761 % 1000000)::int, g % 100
  from generate_series(1, 9000) g;
SQL
[ $? -eq 0 ] || { echo "colcursor: the load of cd failed" >&2; exit 1; }
sleep 5
q -Atc "select count(*) from cc" || exit 1
run() { # label sql: print pgbench's average latency in ms, or fail
  echo "$2;" > "$work/q.sql"
  local out=$work/pgbench-$1.log st ms
  "$bin/pgbench" -h "$work" -p $port -d postgres -n -M prepared -c 1 -T $secs \
    -f "$work/q.sql" > "$out" 2>&1
  st=$?
  ms=$(sed -n 's/^latency average = \([0-9.]*\) ms/\1/p' "$out")
  if [ $st -ne 0 ] || [ -z "$ms" ]; then
    { echo "colcursor: pgbench failed on: $2"; cat "$out"; } >&2
    return 1
  fi
  echo "$ms"
}
printf '| qual | rows | pushed ms | not pushed ms | ratio |\n| --- | --: | --: | --: | --: |\n'
for k in 1000 10000 100000 500000 1000001; do
  rows=$(q -Atc "select count(*) from cc where x < $k")
  a=$(run a "select count(*) from cc where x < $k") || exit 1
  b=$(run b "select count(*) from cc where x + 0 < $k") || exit 1
  printf '| count, x < %s | %s | %s | %s | %s |\n' $k $rows $a $b $(echo "scale=2; $b / $a" | bc)
  a=$(run a "select sum(y) from cc where x < $k") || exit 1
  b=$(run b "select sum(y) from cc where x + 0 < $k") || exit 1
  printf '| sum(y), x < %s | %s | %s | %s | %s |\n' $k $rows $a $b $(echo "scale=2; $b / $a" | bc)
done
# id ascends with the load: a row group's zonemap rules most out.
for k in 20000 200000 1000000; do
  rows=$(q -Atc "select count(*) from cc where id <= $k")
  a=$(run a "select count(*) from cc where id <= $k") || exit 1
  b=$(run b "select count(*) from cc where id + 0 <= $k") || exit 1
  printf '| count, id <= %s (zonemaps) | %s | %s | %s | %s |\n' $k $rows $a $b $(echo "scale=2; $b / $a" | bc)
done
# Rows of the delta store alone.
for k in 1000 100000; do
  rows=$(q -Atc "select count(*) from cd where x < $k")
  a=$(run a "select count(*) from cd where x < $k") || exit 1
  b=$(run b "select count(*) from cd where x + 0 < $k") || exit 1
  printf '| count, x < %s (delta rows only) | %s | %s | %s | %s |\n' $k $rows $a $b $(echo "scale=2; $b / $a" | bc)
done
rows=$(q -Atc "select count(*) from cc where s = 's7'")
a=$(run a "select count(*) from cc where s = 's7'") || exit 1
b=$(run b "select count(*) from cc where s || '' = 's7'") || exit 1
printf "| count, s = 's7' (dictionary) | %s | %s | %s | %s |\n" $rows $a $b $(echo "scale=2; $b / $a" | bc)
a=$(run a "select count(*) from cc where t < '01'") || exit 1
b=$(run b "select count(*) from cc where t || '' < '01'") || exit 1
rows=$(q -Atc "select count(*) from cc where t < '01'")
printf "| count, t < '01' (no dictionary) | %s | %s | %s | %s |\n" $rows $a $b $(echo "scale=2; $b / $a" | bc)
