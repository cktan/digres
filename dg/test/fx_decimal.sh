#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that fx runs aggregates of decimal64 and date columns of a column
# store table, and of expressions of decimals, and gives the answers of
# PostgreSQL's executor.
# 1. Load sealed and delta rows with nulls, deletes and updates.
# 2. Run a battery of statements on the column store table and on a row
#    store copy of it, which never takes the fx path, and compare.
# 3. Verify which statements take the fx path and which stay: an aggregate
#    of a decimal constant takes it (ISSUE 1.89), if the statement names a
#    column.
# 4. Verify an error of a row the filter keeps, and none of a row it drops.
# 5. Verify a short key that a wide delta row keeps out of line is grouped.
# 6. Verify a deleted row of a text key makes no group.
# 7. Verify the text keys of a scan fail past their limit of memory.
# Steps 5 to 7 need a debug sm's row groups, and a release sm skips them.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
digres=${DIGRES:-$root/dg/build/digres}
# A release sm's row groups are full at 10,000 rows or 128 MiB, a debug
# one's at 1,000 or 1 MiB (sm/sm3/src/colstore/colstore.h). The checks
# that need the debug sizes are skipped on a release sm (ISSUE.md 1.22).
release_sm=0
grep -q '^sm .*-DNDEBUG' <<< "$("$digres" --build)" && release_sm=1
psql=$root/ext/pg18.6/install/bin/psql
mkdir -p "$root/bench/build/fx-decimal"
work=$(mktemp -d "$root/bench/build/fx-decimal/test.XXXXXX")
socket=$(mktemp -d /tmp/fx-decimal.XXXXXX)
export TMPDIR=$work PGHOST=$socket PGDATABASE=postgres
export PATH=$root/ext/pg18.6/install/bin:$PATH
server=
# End the server, and remove the run's directory if the test passed: a data
# directory a run fills the disk. A test that failed keeps it.
cleanup() {
  local status=$?
  if [[ -n $server ]]; then
    kill -TERM "$server" 2>/dev/null || true
    wait "$server" || true
  fi
  rmdir "$socket"
  if (( status == 0 )); then
    rm -rf "$work"
  else
    echo "$(basename "$0" .sh): kept $work"
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'tail -n 20 "$work"/{init,server,psql}.log 2>/dev/null || true' ERR

"$digres" --init "$work/data" > "$work/init.log" 2>&1
"$digres" -D "$work/data" -k "$socket" -h '' > "$work/server.log" 2>&1 &
server=$!
for _ in $(seq 300); do
  if grep -q 'ready to accept connections' "$work/server.log"; then break; fi
  kill -0 "$server" 2> /dev/null || break
  sleep 0.1
done
grep -q 'ready to accept connections' "$work/server.log"

q() { "$psql" -XAtq -v ON_ERROR_STOP=1 "$@" 2>> "$work/psql.log"; }

# 1. The data: fx_dec is a column store table, and rs_dec, from the same
#    statements, a row store table, which PostgreSQL's executor alone runs.
cat > "$work/setup.sql" <<'SQL'
CREATE TABLE fx_dec (id int, k int, q numeric(15,2), p numeric(15,2),
                     d numeric(15,2), t numeric(15,2), a numeric(17,0),
                     s numeric(10,3), sd date) WITH (storage = columnar);
INSERT INTO fx_dec
SELECT i, i % 7,
       CASE WHEN i % 97 = 0 THEN NULL ELSE (1 + i % 50)::numeric(15,2) END,
       (900 + (i % 1000) * 0.37)::numeric(15,2),
       CASE WHEN i % 89 = 0 THEN NULL ELSE ((i % 11) * 0.01)::numeric(15,2) END,
       ((i % 9) * 0.01)::numeric(15,2),
       (i * 7919 % 100000000)::numeric(17,0),
       ((i % 2000) * 0.003 - 2.5)::numeric(10,3),
       CASE WHEN i % 101 = 0 THEN NULL ELSE date '1992-01-01' + (i % 2500) END
FROM generate_series(1, 24000) AS src(i);
DELETE FROM fx_dec WHERE id % 211 = 0;
UPDATE fx_dec SET p = 1234.56 WHERE id % 307 = 0;
INSERT INTO fx_dec VALUES
  (24001, 0, 24.00, 9999999999.99, 0.06, 0.08, 1, 1.234, date '1994-06-01'),
  (24002, 1, NULL, NULL, NULL, NULL, NULL, NULL, NULL),
  (24003, 2, 23.99, -5.50, 0.05, 0.00, -7, -1.2345, date '1993-12-31'),
  (24004, 2, -0.01, 0.01, 0.07, 0.01, 0, 0.000, date '1994-01-01');
CREATE TABLE fx_txt (id int, c1 char(1), c2 varchar(10), c3 char(4), k int,
                     v numeric(15,2), sd date) WITH (storage = columnar);
INSERT INTO fx_txt
SELECT i, CASE WHEN i % 31 = 0 THEN NULL ELSE (ARRAY['A','N','R'])[1 + i % 3] END,
       CASE WHEN i % 37 = 0 THEN NULL
            ELSE (ARRAY['x','yy','zzz','','a b','é'])[1 + i % 6] END,
       (ARRAY['ab','abcd','b','c  '])[1 + i % 4],
       i % 5, (i % 977)::numeric(15,2) / 7,
       date '1995-01-01' + (i % 900)
FROM generate_series(1, 20000) AS src(i);
DELETE FROM fx_txt WHERE id % 113 = 0;
INSERT INTO fx_txt VALUES (20001, 'Z', 'longer one', 'zz', 9, 1.50, date '1996-01-01'),
                          (20002, NULL, NULL, NULL, NULL, NULL, NULL),
                          (20003, 'A', 'x', 'ab', 0, -2.25, date '1996-01-02');
ANALYZE fx_txt;
CREATE TABLE fx_empty (q numeric(15,2), sd date) WITH (storage = columnar);
CREATE TABLE fx_big (a numeric(17,0), b numeric(17,0), c int)
  WITH (storage = columnar);
INSERT INTO fx_big VALUES (10000000, 10000000, 1), (99999999999999999, 2, 2),
                          (3, 4, 3);
SQL
q -f "$work/setup.sql" > /dev/null
rowstore() { sed -e 's/ WITH (storage = columnar)//' -e 's/\bfx_/rs_/g'; }
rowstore < "$work/setup.sql" | q -f - > /dev/null

# 2. The battery. Each line is one statement.
cat > "$work/battery.sql" <<'SQL'
SELECT count(*), count(q), sum(q), min(q), max(q) FROM fx_dec;
SELECT count(p), sum(p), min(p), max(p) FROM fx_dec;
SELECT count(d), sum(d), min(d), max(d), sum(t), sum(a), min(a), max(a) FROM fx_dec;
SELECT count(s), sum(s), min(s), max(s) FROM fx_dec;
SELECT count(*), count(sd) FROM fx_dec;
SELECT sum(p * d) FROM fx_dec;
SELECT sum(p * (1 - d)) FROM fx_dec;
SELECT sum(p * (1 - d) * (1 + t)) FROM fx_dec;
SELECT sum(p * d * t), min(p * d), max(p - d), count(p * d) FROM fx_dec;
SELECT sum(p + 1.005), sum(p - 0.5), sum(s * 2), min(s + q) FROM fx_dec;
SELECT sum(a + q), sum(q * s) FROM fx_dec;
SELECT count(*) FROM fx_dec WHERE q < 24;
SELECT count(*) FROM fx_dec WHERE q <= 24;
SELECT count(*) FROM fx_dec WHERE q = 24;
SELECT count(*) FROM fx_dec WHERE q <> 24;
SELECT count(*) FROM fx_dec WHERE q >= 24.0;
SELECT count(*) FROM fx_dec WHERE q > 24.5;
SELECT count(*) FROM fx_dec WHERE q > 23.995;
SELECT count(*) FROM fx_dec WHERE q < 23.995;
SELECT count(*) FROM fx_dec WHERE q = 23.995;
SELECT count(*) FROM fx_dec WHERE d BETWEEN 0.05 AND 0.07;
SELECT count(*) FROM fx_dec WHERE s < -1.2345;
SELECT count(*) FROM fx_dec WHERE s >= 0;
SELECT count(*) FROM fx_dec WHERE s = 1.234;
SELECT count(*) FROM fx_dec WHERE a > 1000000;
SELECT count(*) FROM fx_dec WHERE a < -1;
SELECT count(*), sum(p) FROM fx_dec WHERE q < 0;
SELECT count(*), sum(p) FROM fx_dec WHERE q > 1000;
SELECT count(*) FROM fx_dec WHERE sd >= date '1994-01-01';
SELECT count(*) FROM fx_dec WHERE sd > date '1994-01-01';
SELECT count(*) FROM fx_dec WHERE sd < date '1994-01-01';
SELECT count(*) FROM fx_dec WHERE sd <= date '1994-01-01';
SELECT count(*) FROM fx_dec WHERE sd = date '1994-01-01';
SELECT count(*) FROM fx_dec WHERE sd <> date '1994-01-01';
SELECT count(*) FROM fx_dec WHERE sd < date '1994-01-01' + interval '1 year';
SELECT count(*) FROM fx_dec WHERE sd <= date '1994-01-01' + interval '90 days';
SELECT count(*) FROM fx_dec WHERE sd > date '1994-01-01' + interval '12 hours';
SELECT count(*) FROM fx_dec WHERE sd >= date '1994-01-01' + interval '12 hours';
SELECT count(*) FROM fx_dec WHERE sd < timestamp '1994-01-01 12:00';
SELECT count(*) FROM fx_dec WHERE sd <= timestamp '1994-01-01 12:00';
SELECT count(*) FROM fx_dec WHERE sd = timestamp '1994-01-01 00:00';
SELECT count(*) FROM fx_dec WHERE sd < timestamp '1993-12-31 23:59:59.999999';
SELECT count(*) FROM fx_dec WHERE sd >= timestamp '1993-12-31 23:59:59.999999';
SELECT count(*) FROM fx_dec WHERE sd < timestamp '1969-06-01 12:00';
SELECT count(*) FROM fx_dec WHERE sd > timestamp '1969-06-01 12:00';
SELECT count(*) FROM fx_dec WHERE sd >= date '1994-01-01' AND sd < date '1995-01-01';
SELECT sum(p * d) FROM fx_dec WHERE sd >= date '1994-01-01' AND sd < date '1994-01-01' + interval '1 year' AND d BETWEEN 0.05 AND 0.07 AND q < 24;
SELECT sum(p * (1 - d)), sum(p), count(*) FROM fx_dec WHERE sd <= date '1998-12-01' - interval '90 days' AND q >= 10 AND k <> 3;
SELECT count(*), sum(q), min(s) FROM fx_dec WHERE q < 30 AND d > 0.02 AND t <= 0.05 AND a > 5 AND s > -1 AND id > 100;
SELECT count(*), sum(q) FROM fx_dec WHERE k = 2 AND q < 24 AND id <> 5;
SELECT k, count(*), sum(p), min(q), max(q) FROM fx_dec GROUP BY k ORDER BY k;
SELECT k, sum(p * (1 - d)), sum(p * (1 - d) * (1 + t)), sum(q), count(d) FROM fx_dec GROUP BY k ORDER BY k;
SELECT k, count(*), sum(q) FROM fx_dec WHERE sd >= date '1994-01-01' AND q < 24 GROUP BY k ORDER BY k;
SELECT sd, count(*), sum(q) FROM fx_dec WHERE sd < date '1992-02-01' GROUP BY sd ORDER BY sd;
SELECT k, min(s), max(s), sum(s) FROM fx_dec WHERE d > 0.03 GROUP BY k ORDER BY k;
SELECT c1, count(*), sum(v), avg(v), min(v), max(v) FROM fx_txt GROUP BY c1 ORDER BY c1;
SELECT c2, count(*), sum(v), avg(v) FROM fx_txt GROUP BY c2 ORDER BY c2;
SELECT c3, count(*), sum(v) FROM fx_txt GROUP BY c3 ORDER BY c3;
SELECT c1, c3, count(*), avg(v), sum(v * 2) FROM fx_txt GROUP BY c1, c3 ORDER BY c1, c3;
SELECT c1, c2, k, count(*), sum(v), count(v) FROM fx_txt GROUP BY c1, c2, k ORDER BY c1, c2, k;
SELECT k, c1, count(*) FROM fx_txt WHERE sd <= date '1997-06-01' - interval '90 days' AND v > 1 GROUP BY k, c1 ORDER BY k, c1;
SELECT c1, avg(v), avg(v * 3), avg(v + 0.001) FROM fx_txt WHERE k <> 2 GROUP BY c1 ORDER BY c1;
SELECT c1, count(*) FROM fx_txt WHERE v < 0 GROUP BY c1 ORDER BY c1;
SELECT avg(v), avg(v * v), count(*) FROM fx_txt;
SELECT avg(v) FROM fx_txt WHERE v > 100000;
SELECT c1, sum(v) FROM fx_txt GROUP BY c1 HAVING count(*) > 3 ORDER BY c1;
SELECT count(c1), count(c2) FROM fx_txt;
SELECT count(*), sum(q), min(q) FROM fx_empty;
SELECT count(*) FROM fx_empty WHERE sd < date '1994-01-01' AND q < 3;
SELECT sum(a * b), max(a - b) FROM fx_big WHERE c <> 2;
SELECT sum(a * b) FROM fx_big WHERE a < 20000000;
SELECT k, sum(1.5), min(1.5), max(1.5), avg(1.5), count(1.5) FROM fx_dec GROUP BY k ORDER BY k;
SELECT sum(1.5), min(1.5), max(1.5), avg(1.5), count(1.5) FROM fx_dec WHERE q < 24;
SELECT sum(1.5), sum(k), sum(p * 1.5) FROM fx_dec;
SELECT sum(1.0 + 0.5), sum(q) FROM fx_dec;
SELECT sum(1.5) FROM fx_dec;
SELECT sum(1.5), sum(q) FROM fx_empty;
SELECT id, sum(1.5), avg(1.5), count(q) FROM fx_dec GROUP BY id ORDER BY id;
SELECT sum(1.5), count(1.5) FROM fx_dec WHERE k > 100;
SQL
{ echo "SET work_mem = '64kB';"; cat "$work/battery.sql"; } |
  q -f - > "$work/battery.on"
{ echo "SET work_mem = '64kB';"; rowstore < "$work/battery.sql"; } |
  q -f - > "$work/battery.off"
diff -u "$work/battery.off" "$work/battery.on"
# A few answers fixed by hand, so that two wrong paths cannot agree.
[[ $(q -c "SELECT sum(a), count(*) FROM fx_big") == '99999999999999999+10000003|3' ]] ||
  [[ $(q -c "SELECT sum(a), count(*) FROM fx_big") == '100000000010000002|3' ]]
[[ $(q -c "SELECT count(*), min(q) FROM fx_dec WHERE id > 24000") == '4|-0.01' ]]
[[ $(q -c "SELECT sum(1.5), count(q) FROM fx_dec WHERE id > 24000") == '6.0|3' ]]
[[ $(q -c "SELECT min(p), max(p) FROM fx_dec WHERE id > 24000") == '-5.50|9999999999.99' ]]

# 3. Which statements take the path.
explain() { # statement
  q -c "EXPLAIN (COSTS OFF) $1" |
    grep -cE 'Custom Scan \(FX colstore aggregate\)' || true
}
for stmt in \
  "SELECT count(*), sum(q), min(q), max(q) FROM fx_dec" \
  "SELECT sum(p * d) FROM fx_dec" \
  "SELECT sum(p * (1 - d) * (1 + t)) FROM fx_dec" \
  "SELECT sum(p + 1.005) FROM fx_dec" \
  "SELECT count(*) FROM fx_dec WHERE q < 24" \
  "SELECT count(*) FROM fx_dec WHERE s < -1.2345" \
  "SELECT count(*) FROM fx_dec WHERE sd < date '1994-01-01' + interval '1 year'" \
  "SELECT count(*) FROM fx_dec WHERE sd <= timestamp '1994-01-01 12:00'" \
  "SELECT count(*) FROM fx_dec WHERE sd = timestamp '1994-01-01 00:00'" \
  "SELECT sum(p * d) FROM fx_dec WHERE sd >= date '1994-01-01' AND sd < date '1995-01-01' AND d BETWEEN 0.05 AND 0.07 AND q < 24" \
  "SELECT k, sum(p * (1 - d)), count(*) FROM fx_dec GROUP BY k" \
  "SELECT sd, count(*) FROM fx_dec GROUP BY sd" \
  "SELECT c1, count(*), sum(v), avg(v) FROM fx_txt GROUP BY c1" \
  "SELECT c1, c3, k, avg(v * 2) FROM fx_txt GROUP BY c1, c3, k" \
  "SELECT k, c2, count(*) FROM fx_txt WHERE v > 1 GROUP BY c2, k" \
  "SELECT k, sum(1.5) FROM fx_dec GROUP BY k" \
  "SELECT count(1.5) FROM fx_dec WHERE q < 24" \
  "SELECT sum(1.5), sum(p) FROM fx_dec" \
  "SELECT count(*) FROM fx_dec WHERE q < 24 AND k <> 3"; do
  [[ $(explain "$stmt") == 1 ]] || { echo "not on fx: $stmt"; exit 1; }
done
for stmt in \
  "SELECT count(c1) FROM fx_txt" \
  "SELECT c1, count(c2) FROM fx_txt GROUP BY c1" \
  "SELECT c1 || 'x', count(*) FROM fx_txt GROUP BY c1 || 'x'" \
  "SELECT c1, count(*) FROM fx_txt WHERE c1 = 'A' GROUP BY c1" \
  "SELECT sum(p / d) FROM fx_dec" \
  "SELECT sum(-p) FROM fx_dec" \
  "SELECT sum(1.5) FROM fx_dec" \
  "SELECT sum(p::numeric(30,5)) FROM fx_dec" \
  "SELECT count(*) FROM fx_dec WHERE sd = timestamp '1994-01-01 12:00'" \
  "SELECT count(*) FROM fx_dec WHERE sd <> timestamp '1994-01-01 00:00'" \
  "SELECT count(*) FROM fx_dec WHERE q < 24 OR d > 0.05" \
  "SELECT count(*) FROM fx_dec WHERE p * d < 5" \
  "SELECT count(*) FROM fx_dec WHERE q < d" \
  "SELECT count(*) FROM fx_dec WHERE sd < now()" \
  "SELECT k, count(*) FROM fx_dec GROUP BY k, q" \
  "SELECT q, count(*) FROM fx_dec GROUP BY q" \
  "SELECT max(sd) FROM fx_dec"; do
  [[ $(explain "$stmt") == 0 ]] || { echo "on fx, and must not be: $stmt"; exit 1; }
done
# A row store table never takes it.
[[ $(explain "SELECT sum(p * d) FROM rs_dec WHERE q < 24") == 0 ]]

# 4. An error of a row the filter keeps is raised, as PostgreSQL's executor
#    raises it; a row the filter drops has none.
fail() { # statement: its error, the first line
  "$psql" -XAtq -c "$1" 2>&1 >/dev/null | head -n 1 || true
}
stmt="SELECT sum(a * b) FROM @T WHERE c <> 3"
on=$(fail "${stmt//@T/fx_big}")
off=$(fail "${stmt//@T/rs_big}")
[[ -n $on && $on == "$off" ]] || { echo "error differs: '$on' and '$off'"; exit 1; }
[[ $(explain "${stmt//@T/fx_big}") == 1 ]]

# Steps 5 to 7 load too few rows to fill a release sm's row group, so
# the planner has no statistics, and declines fx.
if (( release_sm )); then
  echo "fx_decimal: PASSED, steps 5 to 7 skipped on a release sm"
  exit 0
fi

# 5. A short text key that a wide row keeps out of line is grouped on fx
#    (dg issue 100).
# 1. Load 2,000 rows of a varchar(64) key and 35 text columns of 63 bytes
#    into an empty table: the row groups that fill are sealed, and hold
#    each key in line; a debug build's fill by bytes.
# 2. Insert 3 such rows with a third key: each is past 2,000 bytes in the
#    delta store, which keeps its key, the longest value, out of line.
# 3. Confirm GROUP BY k is on fx, and gives the groups, as the row store.
cols=$(for i in $(seq 35); do printf ', t%d text' "$i"; done)
vals=$(for i in $(seq 35); do printf ", repeat('v', 63)"; done)
for t in fx_wide rs_wide; do
  with=; [[ $t == fx_wide ]] && with='WITH (storage = columnar)'
  q <<SQL
CREATE TABLE $t (k varchar(64) $cols) $with;
INSERT INTO $t SELECT repeat(CASE WHEN i % 2 = 0 THEN 'a' ELSE 'b' END, 64) $vals
FROM generate_series(1, 2000) AS src(i);
ANALYZE $t;
INSERT INTO $t SELECT repeat('c', 64) $vals FROM generate_series(1, 3);
SQL
done
stmt="SELECT k, count(*) FROM @T GROUP BY k"
[[ $(explain "${stmt//@T/fx_wide}") == 1 ]]
groups() { q -c "$1" | sort | sed -E 's/^(.)\1{63}\|/\1|/' | tr '\n' ' '; }
on=$(groups "${stmt//@T/fx_wide}")
[[ $on == 'a|1000 b|1000 c|3 ' ]] || { echo "fx_wide's groups: '$on'"; exit 1; }
[[ $(groups "${stmt//@T/rs_wide}") == "$on" ]]

# 6. A deleted row of a flat text key is not read, and makes no group
#    (ISSUE 1.18).
# 1. Delete the 3 delta rows of the third key, which sit out of line.
# 2. Confirm GROUP BY k gives the two groups of the sealed rows, as the
#    row store.
for t in fx_wide rs_wide; do
  q -c "DELETE FROM $t WHERE k = repeat('c', 64)"
done
on=$(groups "${stmt//@T/fx_wide}")
[[ $on == 'a|1000 b|1000 ' ]] || { echo "fx_wide's groups after delete: '$on'"; exit 1; }
[[ $(groups "${stmt//@T/rs_wide}") == "$on" ]]

# 7. The text keys of a scan have a limit of memory, and the scan fails past
#    it, if the statistics were wrong (ISSUE 2.11).
# 1. Load 2,000 rows of 100 distinct keys of varchar(32), and ANALYZE: the
#    statistics say 100 keys, and GROUP BY k is on fx.
# 2. Insert 700,000 rows of distinct keys, with no ANALYZE: the plan stays.
# 3. Confirm the statement fails with the limit's error, and no file is left.
# 4. Run ANALYZE: the statistics say many keys, the statement leaves fx and
#    gives the 700,100 groups.
q <<'SQL'
CREATE TABLE fx_keys (k varchar(32), v int) WITH (storage = columnar);
INSERT INTO fx_keys SELECT 'k' || (i % 100), i FROM generate_series(1, 2000) AS src(i);
ANALYZE fx_keys;
SQL
stmt="SELECT count(*) FROM (SELECT k FROM fx_keys GROUP BY k) AS g"
[[ $(explain "SELECT k, count(*) FROM fx_keys GROUP BY k") == 1 ]]
q -c "INSERT INTO fx_keys SELECT md5(i::text), i FROM generate_series(1, 700000) AS src(i)"
err=$(fail "SELECT k, count(*) FROM fx_keys GROUP BY k")
[[ $err == *'the text keys of a column store scan outgrow the memory limit'* ]] ||
  { echo "no limit error: '$err'"; exit 1; }
q -c "ANALYZE fx_keys"
[[ $(explain "SELECT k, count(*) FROM fx_keys GROUP BY k") == 0 ]]
[[ $(q -c "$stmt") == 700100 ]] || { echo "groups: '$(q -c "$stmt")'"; exit 1; }

echo "fx_decimal: PASSED"
