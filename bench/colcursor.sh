#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# colcursor.sh -- time scans of a column store table whose qual the row
# cursor can push into its filter (x < K) against the same qual it cannot
# (x + 0 < K), so each row is read and the executor tests it.
#
#   bench/colcursor.sh
#
# It starts its own digres, the release build dg/build/digres-release, on
# port PORT (55440), with its data under build/colcursor. PGBIN is
# PostgreSQL 18's bin, for psql and pgbench (../ext/pg18.6/install/bin).
# SECONDS_PER (5) is the seconds of pgbench for each query: prepared, one
# client. It prints a table: the average latency in ms of each pair, and
# the ratio. The numbers are in README.md section 3.
#
# 1. Start the release server on a data directory under build/.
# 2. Load 2,000,000 rows: x uniform (no row group is pruned by its
#    zonemap), y small, s low-cardinality text (a dictionary), t md5 text
#    (no dictionary).
# 3. For each pair of quals, run pgbench with each.
# 4. Print one row for each pair.
cd "$(dirname "$0")" || exit 1
root=$PWD/..
bin=${PGBIN:-$root/ext/pg18.6/install/bin}
work=$PWD/build/colcursor
port=${PORT:-55440}
secs=${SECONDS_PER:-5}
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
sleep 5
q -Atc "select count(*) from cc"
run() { # label sql
  echo "$2;" > "$work/q.sql"
  "$bin/pgbench" -h "$work" -p $port -d postgres -n -M prepared -c 1 -T $secs \
    -f "$work/q.sql" 2>&1 | sed -n 's/^latency average = \([0-9.]*\) ms/\1/p'
}
printf '| qual | rows | pushed ms | not pushed ms | ratio |\n| --- | --: | --: | --: | --: |\n'
for k in 1000 10000 100000 500000 1000001; do
  rows=$(q -Atc "select count(*) from cc where x < $k")
  a=$(run a "select count(*) from cc where x < $k")
  b=$(run b "select count(*) from cc where x + 0 < $k")
  printf '| count, x < %s | %s | %s | %s | %s |\n' $k $rows $a $b $(echo "scale=2; $b / $a" | bc)
  a=$(run a "select sum(y) from cc where x < $k")
  b=$(run b "select sum(y) from cc where x + 0 < $k")
  printf '| sum(y), x < %s | %s | %s | %s | %s |\n' $k $rows $a $b $(echo "scale=2; $b / $a" | bc)
done
rows=$(q -Atc "select count(*) from cc where s = 's7'")
a=$(run a "select count(*) from cc where s = 's7'")
b=$(run b "select count(*) from cc where s || '' = 's7'")
printf "| count, s = 's7' (dictionary) | %s | %s | %s | %s |\n" $rows $a $b $(echo "scale=2; $b / $a" | bc)
a=$(run a "select count(*) from cc where t < '01'")
b=$(run b "select count(*) from cc where t || '' < '01'")
rows=$(q -Atc "select count(*) from cc where t < '01'")
printf "| count, t < '01' (no dictionary) | %s | %s | %s | %s |\n" $rows $a $b $(echo "scale=2; $b / $a" | bc)
