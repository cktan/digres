#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that fx runs aggregates of an int4 column of a column store
# table, grouped by that column or not, and gives the answers of
# PostgreSQL's executor.
# 1. Load sealed and delta rows with nulls, deletes and updates.
# 2. Run a battery of statements on the column store tables and on row
#    store copies of them, which never take the fx path, and compare.
# 3. Verify which statements take the fx path and which stay.
# 4. Verify an uncommitted update, its rollback, and a repeatable read.
# 5. Run the aggregate from concurrent sessions.
# 6. Verify groups past fx's memory limit spill to temporary files, and
#    that work_mem sets the limit.
# 9. Verify min and max of a real give back a signaling NaN's bits.
# 10. Verify aggregates over a join of two column store tables.
# 11. Verify the planner's rows and cost for an aggregate on fx.
# 12. Verify an aggregate on fx does not read the _id files.
# 13. Verify EXPLAIN ANALYZE shows the rows through fx, and its spill.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
digres=${DIGRES:-$root/dg/build/digres}
psql=$root/ext/pg18.6/install/bin/psql
mkdir -p "$root/bench/build/fx-scan"
work=$(mktemp -d "$root/bench/build/fx-scan/test.XXXXXX")
socket=$(mktemp -d /tmp/fx-scan.XXXXXX)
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
# Require statement $2 to fail of a statement_timeout of $1, by its own
# errors, which go to psql.log too.
times_out() {
  local err
  if err=$("$psql" -XAtq -v ON_ERROR_STOP=1 \
    -c "SET statement_timeout = '$1'; $2" 2>&1 > /dev/null); then
    echo "fx_scan: no timeout of $1: $2"
    exit 1
  fi
  printf '%s\n' "$err" >> "$work/psql.log"
  grep -q 'canceling statement due to statement timeout' <<< "$err" || {
    echo "fx_scan: not a timeout: $2: $err"
    exit 1
  }
}

# 1. The data, in column store tables (fx_*) and, from the same
#    statements, in row store tables (rs_*), which PostgreSQL's
#    executor alone runs.
cat > "$work/setup.sql" <<'SQL'
CREATE TABLE fx_rows (id int, x int) WITH (storage = columnar);
INSERT INTO fx_rows
SELECT i, CASE WHEN i % 10 = 0 THEN NULL ELSE i END
FROM generate_series(1, 24000) AS src(i);
DELETE FROM fx_rows WHERE id = 1;
UPDATE fx_rows SET x = 25000 WHERE id = 2;
INSERT INTO fx_rows VALUES (24001, -1);
CREATE TABLE fx_delta (x int) WITH (storage = columnar);
INSERT INTO fx_delta VALUES (NULL), (-1), (1), (1), (5);
CREATE TABLE fx_empty (x int) WITH (storage = columnar);
CREATE TABLE fx_nulls (x int) WITH (storage = columnar);
INSERT INTO fx_nulls SELECT NULL FROM generate_series(1, 3000);
CREATE TABLE fx_dict (id int, x int) WITH (storage = columnar);
INSERT INTO fx_dict
SELECT i, CASE WHEN i % 5 = 0 THEN NULL
               WHEN i % 2 = 0 THEN -2147483647 ELSE 2147483647 END
FROM generate_series(1, 24030) AS src(i);
DELETE FROM fx_dict WHERE id = 2;
UPDATE fx_dict SET x = -1001 WHERE id = 3;
ALTER TABLE fx_dict ADD COLUMN added int DEFAULT -3;
ALTER TABLE fx_dict ADD COLUMN absent int;
-- One column of each fixed-width type, with nulls, deleted rows, delta rows,
-- and floats of the special kinds.
CREATE TABLE fx_mix (k2 smallint, k4 int, k8 bigint, kb boolean,
                     v2 smallint, v4 int, v8 bigint, f4 real,
                     f8 double precision) WITH (storage = columnar);
INSERT INTO fx_mix
SELECT CASE WHEN i % 13 = 0 THEN NULL ELSE i % 7 - 3 END,
       CASE WHEN i % 17 = 0 THEN NULL ELSE i % 11 END,
       CASE WHEN i % 19 = 0 THEN NULL ELSE (i % 5) * 4000000000 END,
       CASE WHEN i % 23 = 0 THEN NULL ELSE i % 3 = 0 END,
       CASE WHEN i % 29 = 0 THEN NULL ELSE i % 1000 - 500 END,
       CASE WHEN i % 31 = 0 THEN NULL ELSE i - 12000 END,
       CASE WHEN i % 37 = 0 THEN NULL ELSE i::bigint * 1000000007 END,
       CASE WHEN i % 41 = 0 THEN NULL ELSE (i % 100) / 8.0 END,
       CASE WHEN i % 43 = 0 THEN NULL ELSE (i % 100) / 7.0 END
FROM generate_series(1, 24000) AS src(i);
DELETE FROM fx_mix WHERE k4 = 3 AND v2 < -400;
UPDATE fx_mix SET v4 = 0 WHERE k2 = 0 AND k4 = 1;
INSERT INTO fx_mix (f4, f8) VALUES ('NaN', 'NaN'), ('Infinity', '-Infinity'),
                                  (-0.0, 0.0);
INSERT INTO fx_mix VALUES (-3, 10, 4000000000, true, 7, 8, 9, 1.5, 2.5);
CREATE TABLE fx_row_store (x int);
INSERT INTO fx_row_store VALUES (NULL), (1);
SQL
q -f "$work/setup.sql" > /dev/null
rowstore() { sed -e 's/ WITH (storage = columnar)//' -e 's/\bfx_/rs_/g'; }
rowstore < "$work/setup.sql" | q -f - > /dev/null

# 2. The battery. Each line is one statement.
cat > "$work/battery.sql" <<'SQL'
SELECT count(*), count(x), sum(x), min(x), max(x) FROM fx_rows;
SELECT count(*) FROM fx_rows WHERE x < 20000;
SELECT count(*) FROM fx_rows WHERE x <= 19999;
SELECT count(*) FROM fx_rows WHERE x = 19999;
SELECT count(*) FROM fx_rows WHERE x <> 19999;
SELECT count(*) FROM fx_rows WHERE x >= 19999;
SELECT count(*) FROM fx_rows WHERE x > 19999;
SELECT count(*), sum(x), min(x), max(x) FROM fx_rows WHERE x < -5;
SELECT count(x), sum(x) FROM fx_rows WHERE x > 23990;
SELECT sum(x), max(x) FROM fx_rows WHERE x > -2147483648;
SELECT min(x), max(x) FROM fx_rows WHERE x < 2147483647;
SELECT count(*), count(x), sum(x), min(x), max(x) FROM fx_delta;
SELECT count(*) FROM fx_delta WHERE x < 2;
SELECT count(*), sum(x) FROM fx_delta WHERE x = 1;
SELECT count(*), count(x), sum(x), min(x), max(x) FROM fx_empty;
SELECT count(x), sum(x), min(x), max(x) FROM fx_nulls;
SELECT count(*) FROM fx_nulls WHERE x < 5;
SELECT count(*), count(x), sum(x), min(x), max(x) FROM fx_dict;
SELECT count(*) FROM fx_dict WHERE x < 0;
SELECT sum(x), count(x) FROM fx_dict WHERE x > 0;
SELECT count(*), sum(added) FROM fx_dict WHERE added < 0;
SELECT count(*), sum(absent) FROM fx_dict WHERE absent < 0;
SELECT count(absent), min(absent) FROM fx_dict;
SELECT count(*) FROM fx_row_store WHERE x < 2;
SELECT count(*), sum(id) FROM fx_rows WHERE x < 100;
SELECT count(*) FROM fx_rows;
SELECT sum(x::bigint) FROM fx_rows;
SELECT count(*) FILTER (WHERE x > 5) FROM fx_rows;
SELECT count(DISTINCT x) FROM fx_rows;
SELECT x, count(*) FROM fx_delta GROUP BY x ORDER BY x;
SELECT x, count(*), count(x), sum(x), min(x), max(x) FROM fx_rows GROUP BY x ORDER BY x;
SELECT x, count(*) FROM fx_rows WHERE x < 20000 GROUP BY x ORDER BY x;
SELECT x, count(*), sum(x) FROM fx_rows WHERE x >= 19999 GROUP BY x ORDER BY x;
SELECT sum(x), x, count(*) FROM fx_delta GROUP BY x ORDER BY x;
SELECT count(*) FROM fx_delta GROUP BY x ORDER BY 1;
SELECT x FROM fx_delta GROUP BY x ORDER BY x;
SELECT x, count(*), sum(x), min(x), max(x) FROM fx_dict GROUP BY x ORDER BY x;
SELECT x, count(*) FROM fx_empty GROUP BY x ORDER BY x;
SELECT x, count(*), count(x), sum(x) FROM fx_nulls GROUP BY x ORDER BY x;
SELECT x, count(*) FROM fx_rows WHERE x < -5 GROUP BY x ORDER BY x;
SELECT x, count(*) FROM fx_rows GROUP BY x ORDER BY x LIMIT 3;
SELECT x, count(*) FROM fx_rows GROUP BY x HAVING count(*) > 1 ORDER BY x;
SELECT id, count(*) FROM fx_rows WHERE id < 5 GROUP BY id ORDER BY id;
SELECT x, id, count(*) FROM fx_rows WHERE id < 5 GROUP BY x, id ORDER BY x, id;
SELECT x, sum(id) FROM fx_rows WHERE x < 5 GROUP BY x ORDER BY x;
SELECT x + 1, count(*) FROM fx_delta GROUP BY x + 1 ORDER BY 1;
SELECT DISTINCT x FROM fx_delta ORDER BY x;
SELECT count(*), count(k2), count(kb), count(f4), sum(v2), sum(v4), min(v8), max(v8), min(f4), max(f4), min(f8), max(f8), min(v2), max(v4) FROM fx_mix;
SELECT count(*), sum(v4) FROM fx_mix WHERE k8 < 4000000000;
SELECT count(*), sum(v2) FROM fx_mix WHERE k2 >= 0;
SELECT count(*), sum(v2) FROM fx_mix WHERE v2 <> 5;
SELECT count(*) FROM fx_mix WHERE k8 = 8000000000;
SELECT count(*), min(f4) FROM fx_mix WHERE k8 > 5;
SELECT count(*) FROM fx_mix WHERE k2 < 100000;
SELECT count(*) FROM fx_mix WHERE k4 <= -1;
SELECT k2, count(*), sum(v4), min(f8), max(f4) FROM fx_mix GROUP BY k2 ORDER BY k2;
SELECT k4, count(*), min(v8), max(v8), sum(v2) FROM fx_mix GROUP BY k4 ORDER BY k4;
SELECT k8, count(*), min(v2) FROM fx_mix GROUP BY k8 ORDER BY k8;
SELECT kb, count(*), count(v4), min(f4), max(f8) FROM fx_mix GROUP BY kb ORDER BY kb;
SELECT k4, count(*), sum(v4) FROM fx_mix WHERE v2 > 0 GROUP BY k4 ORDER BY k4;
SELECT sum(v4), k2 FROM fx_mix WHERE k4 < 5 GROUP BY k2 ORDER BY k2;
SELECT min(f4), max(f4), min(f8), max(f8) FROM fx_mix WHERE k4 = 7;
SELECT k4, min(f4), max(f4) FROM fx_mix WHERE k8 >= 4000000000 GROUP BY k4 ORDER BY k4;
SELECT sum(v8) FROM fx_mix;
SELECT f4, count(*) FROM fx_mix GROUP BY f4 ORDER BY f4;
SELECT count(*) FROM fx_mix WHERE f8 < 1.5;
SELECT avg(v4) FROM fx_mix;
SQL

# A small work_mem, so that the groups of fx_rows spill from the tuplestore
# to a file.
{ echo "SET work_mem = '64kB';"; cat "$work/battery.sql"; } |
  q -f - > "$work/battery.on"
{ echo "SET work_mem = '64kB';"; rowstore < "$work/battery.sql"; } |
  q -f - > "$work/battery.off"
diff -u "$work/battery.off" "$work/battery.on"
# A few answers fixed by hand, so that two wrong paths cannot agree.
[[ $(sed -n 2p "$work/battery.on") == 17999 ]]
[[ $(sed -n 13p "$work/battery.on") == 3 ]]
[[ $(sed -n 15p "$work/battery.on") == '0|0|||' ]]
[[ $(q -c "SELECT x, count(*) FROM fx_delta GROUP BY x ORDER BY x" |
     paste -sd,) == '-1|1,1|2,5|1,|1' ]]

# 3. Which statements take the path.
explain() { # statement
  q -c "EXPLAIN (COSTS OFF) $1" |
    grep -cE 'Custom Scan \(FX colstore aggregate\)' || true
}
for stmt in \
  "SELECT count(*), sum(x) FROM fx_rows WHERE x < 20000" \
  "SELECT count(*) FROM fx_rows WHERE x < 5 AND id > 2" \
  "SELECT min(x), max(x), count(x) FROM fx_delta" \
  "SELECT count(*) FROM fx_dict WHERE x > -2147483648" \
  "SELECT x, count(*), sum(x) FROM fx_rows WHERE x < 20000 GROUP BY x" \
  "SELECT sum(x), x, count(*) FROM fx_delta GROUP BY x" \
  "SELECT count(*) FROM fx_delta GROUP BY x" \
  "SELECT x FROM fx_dict GROUP BY x ORDER BY x" \
  "SELECT id, count(*) FROM fx_rows GROUP BY id" \
  "SELECT count(*), sum(id) FROM fx_rows WHERE x < 100" \
  "SELECT x, sum(id) FROM fx_rows GROUP BY x" \
  "SELECT x, id, count(*) FROM fx_rows GROUP BY x, id" \
  "SELECT count(*), count(k2), count(kb), count(f4), sum(v2), sum(v4), min(v8), max(f8) FROM fx_mix" \
  "SELECT count(*), sum(v4) FROM fx_mix WHERE k8 < 4000000000" \
  "SELECT count(*) FROM fx_mix WHERE k2 >= 0" \
  "SELECT count(*), min(f4) FROM fx_mix WHERE k8 > 5" \
  "SELECT k2, count(*), sum(v4), min(f8), max(f4) FROM fx_mix GROUP BY k2" \
  "SELECT k8, count(*), min(v2) FROM fx_mix GROUP BY k8" \
  "SELECT kb, count(*), min(f4) FROM fx_mix GROUP BY kb" \
  "SELECT k4, count(*), sum(v4) FROM fx_mix WHERE v2 > 0 GROUP BY k4"; do
  [[ $(explain "$stmt") == 1 ]] || { echo "not on fx: $stmt"; exit 1; }
done
for stmt in \
  "SELECT count(*) FROM fx_rows" \
  "SELECT count(*) FROM fx_row_store WHERE x < 2" \
  "SELECT sum(x::bigint) FROM fx_rows" \
  "SELECT count(DISTINCT x) FROM fx_rows" \
  "SELECT x, count(*) FROM fx_rows GROUP BY x HAVING count(*) > 1" \
  "SELECT x + 1, count(*) FROM fx_delta GROUP BY x + 1" \
  "SELECT sum(v8) FROM fx_mix" \
  "SELECT sum(f8) FROM fx_mix" \
  "SELECT f4, count(*) FROM fx_mix GROUP BY f4" \
  "SELECT count(*) FROM fx_mix WHERE f8 < 1.5" \
  "SELECT count(*) FROM fx_mix WHERE k2 < 100000" \
  "SELECT avg(v4) FROM fx_mix" \
  "SELECT x, count(*) FROM fx_row_store GROUP BY x" \
  "SELECT DISTINCT x FROM fx_delta"; do
  [[ $(explain "$stmt") == 0 ]] || { echo "on fx, and must not be: $stmt"; exit 1; }
done
# A row store table never takes it.
[[ $(explain "SELECT count(*), sum(x) FROM rs_rows WHERE x < 20000") == 0 ]]

# 4. Visibility: the same transaction on both paths.
vis() { # the statements of one session, on the tables of one store
  cat <<SQL
BEGIN;
UPDATE fx_delta SET x = 4 WHERE x = 1;
DELETE FROM fx_rows WHERE id = 3;
SELECT count(*), sum(x) FROM fx_delta WHERE x < 5;
SELECT count(*), sum(x) FROM fx_rows WHERE x < 5;
SELECT x, count(*) FROM fx_delta GROUP BY x ORDER BY x;
ROLLBACK;
SELECT x, count(*) FROM fx_delta GROUP BY x ORDER BY x;
SELECT count(*), sum(x) FROM fx_delta WHERE x < 5;
SELECT count(*), sum(x) FROM fx_rows WHERE x < 5;
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT count(*), sum(x) FROM fx_delta WHERE x < 5;
\! $psql -Xq -v ON_ERROR_STOP=1 -c 'UPDATE fx_delta SET x = 50 WHERE x = 1'
SELECT count(*), sum(x) FROM fx_delta WHERE x < 5;
COMMIT;
SELECT count(*), sum(x) FROM fx_delta WHERE x < 5;
UPDATE fx_delta SET x = 1 WHERE x = 50;
SQL
}
vis | q -f - > "$work/vis.on"
vis | rowstore | q -f - > "$work/vis.off"
diff -u "$work/vis.off" "$work/vis.on"

# 5. Concurrent sessions, with different bounds.
pids=()
for bound in -1 0 2 20000; do
  q -c "SELECT count(*), sum(x) FROM fx_rows WHERE x < $bound" \
    > "$work/concurrent-$bound" &
  pids+=("$!")
done
for pid in "${pids[@]}"; do wait "$pid"; done
[[ $(cat "$work/concurrent--1") == '0|' ]]
[[ $(cat "$work/concurrent-0") == '1|-1' ]]
[[ $(cat "$work/concurrent-20000" | cut -d'|' -f1) == 17999 ]]

# 6. A column store table is refused to a SERIALIZABLE transaction, as
#    it is on PostgreSQL's executor: it takes no SIREAD lock.
# 1. Run an aggregate of a column store table in SERIALIZABLE.
# 2. Confirm sm's error, not a result.
if q -c "BEGIN ISOLATION LEVEL SERIALIZABLE; SELECT count(*) FROM fx_rows" \
  > /dev/null 2>&1; then
  echo "fx_scan: SERIALIZABLE read of a column store table worked" >&2
  exit 1
fi
grep -q 'cannot be used in a SERIALIZABLE transaction' "$work/psql.log"

# 7. Row groups are pruned by the qual's bound, as on the standard scan.
# 1. Count the batches fx reads for a statement.
# 2. With no qual every row group is read.
# 3. A qual that no value of a row group meets prunes it: fewer batches.
# 4. A qual that some rows meet reads the row group whole, and the
#    result is the same as on the row store twin.
batches() {
  q -c "EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) $1" |
    sed -n 's/.*FX batches read: //p'
}
# A scan queues the seal of the rows, a background job: wait for its row
# groups, thirty seconds at most, as the checks of server.sh do.
for _ in $(seq 300); do
  [[ $(batches "SELECT count(x) FROM fx_rows") -ge 20 ]] && break
  sleep 0.1
done
all_n=$(batches "SELECT count(x) FROM fx_rows")
none_n=$(batches "SELECT count(x) FROM fx_rows WHERE x < -5")
beyond_n=$(batches "SELECT count(x) FROM fx_rows WHERE x > 1000000")
some_n=$(batches "SELECT count(x) FROM fx_rows WHERE x < 100")
# The delta rows are one batch, and are never pruned.
[[ $all_n -ge 20 ]]
[[ $none_n -eq 1 ]]
[[ $beyond_n -eq 1 ]]
[[ $some_n -le 2 ]]

# 7b. Both ends of a range prune, and so does a decimal (ISSUE 2.12).
# 1. Make a column store table whose int, date and decimal columns grow
#    with the row number, and the row store twin; wait for its row groups.
# 2. A range of 1,000 rows of each column reads the row groups that hold
#    it and the delta, not every row group after its lower end.
# 3. So does an equality on the decimal column, and a range of constants
#    finer than the column's scale.
# 4. Each gives the row store twin's count, as do constants that no
#    column value holds.
q <<'SQL'
CREATE TABLE fx_rng (i int, d date, a numeric(12,2))
  WITH (storage = columnar);
INSERT INTO fx_rng
SELECT i, date '2000-01-01' + i / 10, i / 100.0
FROM generate_series(1, 24000) AS src(i);
CREATE TABLE rs_rng (i int, d date, a numeric(12,2));
INSERT INTO rs_rng SELECT * FROM fx_rng;
SQL
for _ in $(seq 300); do
  [[ $(batches "SELECT count(i) FROM fx_rng") -ge 20 ]] && break
  sleep 0.1
done
[[ $(batches "SELECT count(i) FROM fx_rng") -ge 20 ]]
for where in \
  "i >= 5000 AND i < 6000" \
  "d >= date '2001-05-15' AND d < date '2001-08-23'" \
  "d >= date '2001-05-15' AND d < date '2001-05-15' + interval '100 days'" \
  "a >= 50 AND a < 60" \
  "a > 50.00 AND a <= 60.00" \
  "a = 55.55" \
  "a >= 49.999 AND a < 60.001"; do
  n=$(batches "SELECT count(i) FROM fx_rng WHERE $where")
  if [[ $n -gt 3 ]]; then
    echo "fx_scan: $n batches read for $where" >&2
    exit 1
  fi
  [[ $(q -c "SELECT count(i), sum(i) FROM fx_rng WHERE $where") == \
     $(q -c "SELECT count(i), sum(i) FROM rs_rng WHERE $where") ]]
done
for where in \
  "a = 55.555" \
  "a <> 55.55" \
  "a < 0.001" \
  "a > 239.999" \
  "a < 99999999999999.999" \
  "a > -99999999999999.999 AND a <= 0.01"; do
  [[ -n $(batches "SELECT count(i) FROM fx_rng WHERE $where") ]]
  [[ $(q -c "SELECT count(i), sum(i) FROM fx_rng WHERE $where") == \
     $(q -c "SELECT count(i), sum(i) FROM rs_rng WHERE $where") ]]
done

# 8. Groups past fx's memory limit go to temporary files, and the answer
#    is the row store twin's (dg issue 31).
# 1. Make a table of 2.4 million distinct keys: its groups need more
#    than fx's budget, work_mem times hash_mem_multiplier, 8 MB by default,
#    so fx spills, and the row store twin.
# 2. Run issue 31's statement with LIMIT 1: it gives a row, and not an
#    error, and the log shows a temporary file.
# 3. Run the whole aggregate on both stores: the same groups.
# 4. Confirm the statement is on fx, and no temporary file is left.
# 5. Cancel it with a timeout: no temporary file is left either.
# 6. Run it with temp_file_limit of 1 MB: the limit stops it with its
#    own error, and no temporary file is left.
# 7. Run the same statement with work_mem of 2 GB, and temp_file_limit of
#    1 MB: the groups fit fx's budget (ISSUE 2.11), so no file is made,
#    and the limit does not stop it.
# 8. Run a grouped aggregate of 2,700 groups of fx_rows with work_mem of
#    64 kB, the least: fx's budget is 128 kB, and the groups, which fit
#    1 MB, go to files (ISSUE 1.19). The answer is the row store twin's,
#    and no file is left.
q <<'SQL'
CREATE TABLE fx_spill (x int) WITH (storage = columnar);
INSERT INTO fx_spill SELECT i FROM generate_series(1, 2400000) AS src(i);
CREATE TABLE rs_spill (x int);
INSERT INTO rs_spill SELECT i FROM generate_series(1, 2400000) AS src(i);
SQL
agg='SELECT x, count(*), count(x), sum(x), min(x), max(x) FROM'
grouped='GROUP BY x'
rows=$(q -c "SET log_temp_files = 0; $agg fx_spill $grouped LIMIT 1" | grep -c '|')
[[ $rows -eq 1 ]]
grep -q 'temporary file' "$work/server.log"
fx_sum=$(q -c "COPY ($agg fx_spill $grouped) TO STDOUT" | sort | md5sum)
rs_sum=$(q -c "COPY ($agg rs_spill $grouped) TO STDOUT" | sort | md5sum)
[[ $fx_sum == "$rs_sum" ]]
[[ $(explain "$agg fx_spill $grouped") -eq 1 ]]
# fx's spill files are sm0's row files, named pgsql_tmp-<pid>-..., in the
# directory of PostgreSQL's temporary files; sm keeps its own files in
# pgsql_tmp/sm.
leftover() { find "$work/data" -name 'pgsql_tmp-*' -type f | wc -l; }
[[ $(leftover) -eq 0 ]]
# The log has a line for each file, as PostgreSQL's temporary files do: the
# aggregate makes 16 on its first level, and more below.
[[ $(grep -c 'temporary file: path' "$work/server.log") -ge 16 ]]
# The timeout falls while fx writes its files: each is logged as it goes.
before=$(grep -c 'temporary file: path .*pgsql_tmp-' "$work/server.log")
times_out 500ms "SET log_temp_files = 0; $agg fx_spill $grouped"
[[ $(grep -c 'temporary file: path .*pgsql_tmp-' "$work/server.log") -gt $before ]]
[[ $(leftover) -eq 0 ]]
# q keeps the errors of psql in psql.log.
q -c "SET temp_file_limit = '1MB'; $agg fx_spill $grouped" > /dev/null || true
tail -n 1 "$work/psql.log" | grep -q 'exceeds "temp_file_limit"'
[[ $(leftover) -eq 0 ]]
# 7. work_mem sets the budget: with a large one the same groups need no file.
before=$(grep -c 'temporary file: path' "$work/server.log" || true)
big=$(q -c "SET work_mem = '2GB'; SET temp_file_limit = '1MB'; SET log_temp_files = 0; COPY ($agg fx_spill $grouped) TO STDOUT" | sort | md5sum)
[[ $big == "$rs_sum" ]]
[[ $(grep -c 'temporary file: path' "$work/server.log" || true) -eq $before ]]
[[ $(leftover) -eq 0 ]]
# 8. The least work_mem: fx takes it, and spills.
# fx's files only: a tuplestore of PostgreSQL's spills at this work_mem too.
fx_files() { grep -c 'temporary file: path .*pgsql_tmp-' "$work/server.log" || true; }
before=$(fx_files)
small="SET work_mem = '64kB'; SET log_temp_files = 0; COPY (SELECT x, count(*), sum(id) FROM"
fx_small=$(q -c "$small fx_rows WHERE x < 3000 GROUP BY x) TO STDOUT" | sort | md5sum)
[[ $(fx_files) -gt $before ]]
rs_small=$(q -c "$small rs_rows WHERE x < 3000 GROUP BY x) TO STDOUT" | sort | md5sum)
[[ $fx_small == "$rs_small" ]]
[[ $(explain "SELECT x, count(*), sum(id) FROM fx_rows WHERE x < 3000 GROUP BY x") -eq 1 ]]
[[ $(leftover) -eq 0 ]]

# 9. min and max of a real are the value's own bits (dg issue 32).
# 1. Load a binary COPY file with one real, the signaling NaN 7f800001.
# 2. Confirm the aggregate runs on fx.
# 3. Export min and max in binary, and confirm both are 7f800001.
# 4. Confirm PostgreSQL's executor, with HAVING, gives the same bytes.
printf 'PGCOPY\n\377\r\n\0\0\0\0\0\0\0\0\0\0\1\0\0\0\4\177\200\0\1\377\377' \
  > "$work/snan.bin"
q -c "CREATE TABLE fx_float (x real) WITH (storage = columnar)"
q -c "\\copy fx_float FROM '$work/snan.bin' WITH (FORMAT binary)"
[[ $(explain "SELECT min(x), max(x) FROM fx_float") -eq 1 ]]
hex() { od -An -tx1 -v | tr -d ' \n'; }
fx_bits=$(q -c "COPY (SELECT min(x), max(x) FROM fx_float) TO STDOUT (FORMAT binary)" | hex)
pg_bits=$(q -c "COPY (SELECT min(x), max(x) FROM fx_float HAVING count(*) > 0) TO STDOUT (FORMAT binary)" | hex)
[[ $fx_bits == *'000200000004''7f800001''00000004''7f800001ffff' ]]
[[ $fx_bits == "$pg_bits" ]]

# 10. An aggregate over an inner join of two column store tables on equal
#     integer columns runs on fx, and gives the row store twins' answers.
# 1. Make tables with nulls, deleted and updated rows, delta rows, and
#    keys of two widths, and their row store twins.
# 2. Run a battery of joins on both stores: filters on either table, keys
#    of either, two keys, USING, a self join, the tables in either order.
#    A filter passes some rows of a batch, or one, all or none of them.
# 3. Check a few answers by hand, so that two wrong paths cannot agree.
# 4. Confirm the joins are on fx, with the bigger table as the probe side,
#    and that the joins fx does not run stay on PostgreSQL's executor.
# 5. Cancel a join of 180 million rows by a timeout: it stops, and no
#    temporary file is left.
# 6. Cancel a join whose every probe batch gives 200 million rows or more by
#    a timeout of 1 second: it stops in 5, and not at the end of the
#    batch, which takes longer (dg issue 38).
# 7. Join a build side of 86,500 rows of one key: the rows and their table
#    fit fx's join budget of 4 MiB, but not with one more block and a table
#    of twice the size. Each row comes out (ISSUE 1.26).
cat > "$work/join_setup.sql" <<'SQL'
CREATE TABLE fx_ja (id int, k int, k8 bigint, v int, f real)
  WITH (storage = columnar);
INSERT INTO fx_ja
SELECT i, CASE WHEN i % 17 = 0 THEN NULL ELSE i % 60 END,
       (i % 7) * 5000000000, i % 1000 - 500,
       CASE WHEN i % 19 = 0 THEN NULL ELSE (i % 100) / 8.0 END
FROM generate_series(1, 30000) AS src(i);
DELETE FROM fx_ja WHERE id % 1000 = 5;
UPDATE fx_ja SET v = 77 WHERE id % 1000 = 6;
INSERT INTO fx_ja VALUES (30001, 3, 0, 1, 1.5), (30002, NULL, 0, 2, 2.5);
CREATE TABLE fx_jb (k int, k8 bigint, w bigint, g smallint)
  WITH (storage = columnar);
INSERT INTO fx_jb
SELECT CASE WHEN i % 23 = 0 THEN NULL ELSE i % 45 END, (i % 5) * 5000000000,
       i * 1000003, i % 4
FROM generate_series(1, 700) AS src(i);
DELETE FROM fx_jb WHERE w % 11 = 0;
INSERT INTO fx_jb VALUES (3, 0, -5, 1), (NULL, 0, -6, NULL);
CREATE TABLE fx_jc (k int) WITH (storage = columnar);
CREATE TABLE fx_jd (k smallint, v2 smallint) WITH (storage = columnar);
INSERT INTO fx_jd SELECT i % 30, i FROM generate_series(1, 90) AS src(i);
SQL
q -f "$work/join_setup.sql" > /dev/null
rowstore < "$work/join_setup.sql" | q -f - > /dev/null
# The probe side is the table the planner estimates bigger, and that is known
# only once the tables are analyzed.
q -c "ANALYZE fx_ja; ANALYZE fx_jb"
cat > "$work/join_battery.sql" <<'SQL'
SELECT count(*) FROM fx_jd a JOIN fx_jd b ON a.k = b.k;
SELECT count(*) FROM fx_ja JOIN fx_jc ON fx_ja.k = fx_jc.k;
SELECT count(*), count(v), sum(v), min(w), max(w), count(w) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k;
SELECT count(*), sum(v), max(w) FROM fx_ja, fx_jb WHERE fx_ja.k = fx_jb.k;
SELECT count(*), sum(v) FROM fx_ja, fx_jb WHERE fx_jb.k = fx_ja.k AND fx_ja.v < 100;
SELECT count(*), max(w) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k WHERE fx_jb.w > 200000000;
SELECT count(*), sum(v), max(w) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k WHERE fx_ja.v >= 0 AND fx_jb.g < 3;
SELECT g, count(*), sum(v), max(w) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k GROUP BY g ORDER BY g;
SELECT fx_ja.k, count(*), sum(v), max(w) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k GROUP BY fx_ja.k ORDER BY 1;
SELECT fx_jb.k, count(*), min(v), max(f) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k GROUP BY fx_jb.k ORDER BY 1;
SELECT fx_ja.k8, count(*), sum(v) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k AND fx_ja.k8 = fx_jb.k8 GROUP BY fx_ja.k8 ORDER BY 1;
SELECT count(*), sum(v), sum(g) FROM fx_ja JOIN fx_jb USING (k);
SELECT count(*), count(f), min(f), max(f) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k;
SELECT count(*), sum(v) FROM fx_jc JOIN fx_ja ON fx_ja.k = fx_jc.k;
SELECT count(*), sum(a.v2), max(b.v2) FROM fx_jd a JOIN fx_jd b ON a.k = b.k;
SELECT a.k, count(*), sum(b.v2) FROM fx_jd a JOIN fx_jd b ON a.k = b.k WHERE b.v2 < 40 GROUP BY a.k ORDER BY 1;
SELECT count(*), sum(v) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k WHERE fx_ja.k = 3;
SELECT count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k WHERE fx_jb.k < 10;
SELECT count(*), sum(v), min(w) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k WHERE fx_ja.id > 29990;
SELECT count(*), count(v), sum(v), min(w), max(w), count(w) FROM fx_jb JOIN fx_ja ON fx_ja.k = fx_jb.k;
SELECT g, count(*), sum(v), max(w) FROM fx_jb, fx_ja WHERE fx_ja.k = fx_jb.k GROUP BY g ORDER BY g;
SELECT fx_ja.k, count(*), min(v) FROM fx_jb JOIN fx_ja ON fx_ja.k = fx_jb.k WHERE fx_jb.w > 100 GROUP BY fx_ja.k ORDER BY 1;
SELECT count(*), sum(v) FROM fx_jb JOIN fx_ja ON fx_ja.k = fx_jb.k AND fx_ja.k8 = fx_jb.k8 WHERE fx_ja.v < 10;
SELECT count(*), sum(a.v2), max(b.v2) FROM fx_jd a JOIN fx_jd b ON a.k = b.k WHERE a.v2 > 0 AND b.v2 > 0;
SELECT count(*), sum(v) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k WHERE fx_jb.w = 7;
SELECT count(*) FROM fx_ja LEFT JOIN fx_jb ON fx_ja.k = fx_jb.k;
SELECT count(*) FROM fx_ja FULL JOIN fx_jb ON fx_ja.k = fx_jb.k;
SELECT count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k JOIN fx_jd ON fx_jd.k = fx_jb.k;
SELECT count(*) FROM fx_ja JOIN fx_jd ON fx_ja.k = fx_jd.k;
SELECT count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k < fx_jb.k;
SELECT count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k AND fx_ja.v > fx_jb.g;
SELECT count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k + 1 = fx_jb.k;
SELECT count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k HAVING count(*) > 1;
SELECT count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k WHERE fx_ja.v < 5 AND fx_ja.id > 5;
SELECT count(*) FROM fx_ja, fx_jb;
SELECT count(*) FROM fx_ja WHERE k IN (SELECT k FROM fx_jb);
SELECT count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k WHERE fx_jb.k IS NOT NULL;
SELECT count(DISTINCT v) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k;
SELECT fx_ja.k, count(*), sum(w) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k GROUP BY fx_ja.k ORDER BY 1;
SQL
q -f "$work/join_battery.sql" > "$work/join.on"
rowstore < "$work/join_battery.sql" | q -f - > "$work/join.off"
diff -u "$work/join.off" "$work/join.on"
# The self join of fx_jd: 30 keys of 3 rows each, 9 pairs a key.
[[ $(sed -n 1p "$work/join.on") == 270 ]]
# The join of fx_ja and fx_jc, which has no row, is empty.
[[ $(sed -n 2p "$work/join.on") == 0 ]]
joined() { # statement: 1 if it is on fx's join, else 0
  q -c "EXPLAIN (COSTS OFF) $1" | grep -cE 'Custom Scan \(FX colstore join aggregate\)' || true
}
for stmt in \
  "SELECT count(*), sum(v), max(w) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k" \
  "SELECT count(*) FROM fx_ja, fx_jb WHERE fx_ja.k = fx_jb.k" \
  "SELECT g, count(*), sum(v) FROM fx_jb JOIN fx_ja ON fx_ja.k = fx_jb.k GROUP BY g" \
  "SELECT fx_ja.k, count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k WHERE fx_jb.w > 5 GROUP BY fx_ja.k" \
  "SELECT count(*) FROM fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k AND fx_ja.k8 = fx_jb.k8" \
  "SELECT count(*) FROM fx_ja JOIN fx_jb USING (k)" \
  "SELECT count(*) FROM fx_jd a JOIN fx_jd b ON a.k = b.k"; do
  [[ $(joined "$stmt") == 1 ]] || { echo "not on fx's join: $stmt"; exit 1; }
done
while IFS= read -r stmt; do
  [[ $(joined "$stmt") == 0 ]] || { echo "on fx's join, and must not be: $stmt"; exit 1; }
done < <(sed -n '26,$p' "$work/join_battery.sql")
[[ $(joined "SELECT count(*) FROM fx_ja JOIN rs_jb ON fx_ja.k = rs_jb.k") == 0 ]]
# The bigger table is the probe side, whichever way the join is written.
for stmt in "fx_ja JOIN fx_jb ON fx_ja.k = fx_jb.k" "fx_jb JOIN fx_ja ON fx_ja.k = fx_jb.k"; do
  plan=$(q -c "EXPLAIN (COSTS OFF) SELECT count(*) FROM $stmt")
  grep -q 'FX probe table: fx_ja' <<< "$plan"
  grep -q 'FX build table: fx_jb' <<< "$plan"
done
# A join of 180 million rows is stopped by a timeout.
q -c "CREATE TABLE fx_fan (k int, v int) WITH (storage = columnar)"
q -c "INSERT INTO fx_fan SELECT i % 20, i FROM generate_series(1, 60000) AS src(i)"
times_out 700ms "SELECT count(*), sum(a.v) FROM fx_fan a JOIN fx_fan b ON a.k = b.k"
[[ $(leftover) -eq 0 ]]
# One key: each row of a batch joins to all 200,000 rows.
q -c "CREATE TABLE fx_one (k int, v int) WITH (storage = columnar)"
q -c "INSERT INTO fx_one SELECT 1, i FROM generate_series(1, 200000) AS src(i)"
[[ $(joined "SELECT count(*), sum(a.v) FROM fx_one a JOIN fx_one b ON a.k = b.k") == 1 ]]
began=$SECONDS
times_out 1s "SELECT count(*), sum(a.v) FROM fx_one a JOIN fx_one b ON a.k = b.k"
took=$((SECONDS - began))
((took < 5)) || { echo "a join's cancel took $took s, for a timeout of 1 s"; exit 1; }
# 7. A hot key just under the budget: the probe side is the bigger table.
q <<'SQL'
CREATE TABLE fx_hot (k int) WITH (storage = columnar);
INSERT INTO fx_hot SELECT 1 FROM generate_series(1, 86500);
CREATE TABLE fx_hot_probe (k int) WITH (storage = columnar);
INSERT INTO fx_hot_probe SELECT i FROM generate_series(1, 100000) AS src(i);
ANALYZE fx_hot; ANALYZE fx_hot_probe;
SQL
hot="SELECT count(*) FROM fx_hot_probe p JOIN fx_hot b ON p.k = b.k"
grep -q 'FX build table: fx_hot$' <<< "$(q -c "EXPLAIN (COSTS OFF) $hot")"
[[ $(q -c "$hot") == 86500 ]]
[[ $(leftover) -eq 0 ]]

# 11. The planner's rows and cost of an aggregate on fx (ISSUE 2.18): a plan
#     over it is made from them.
# 1. Make a column store table with a column of 7 values, one of 6,000 and
#    one of a value a row, and analyze it.
# 2. The rows of a GROUP BY are near the count of the values (within a factor
#    of 2, as ANALYZE reads a random sample where they are many), for one key,
#    two keys, and a join; and are 1 with no key.
# 3. The cost is over 0, and grows with the columns read, and is below that
#    of PostgreSQL's executor, which a HAVING calls for.
# 4. A sort over the groups is planned for as many rows.
# 5. With too little memory for the groups, the cost counts the spill.
q <<'SQL'
CREATE TABLE fx_est (id int, few int, many int, a int, b bigint, c bigint)
  WITH (storage = columnar);
INSERT INTO fx_est
SELECT i, i % 7, i % 6000, i % 100, i, i FROM generate_series(1, 24000) AS src(i);
ANALYZE fx_est;
SQL
estimate() { # rows | cost, statement, node: of the plan's first such node
  q -c "EXPLAIN $2" | grep -m1 -F "$3" | case $1 in
    rows) sed 's/.* rows=\([0-9]*\) .*/\1/' ;;
    cost) sed 's/.*\.\.\([0-9]*\)\..*/\1/' ;;
  esac
}
near() { # low, high, statement: fx's rows are from low to high
  local n
  n=$(estimate rows "$3" 'Custom Scan (FX')
  ((n >= $1 && n <= $2)) || { echo "$n rows, not $1 to $2: $3"; exit 1; }
}
near 1 1 "SELECT sum(a) FROM fx_est"
near 7 7 "SELECT few, sum(a) FROM fx_est GROUP BY few"
near 3000 12000 "SELECT many, sum(a) FROM fx_est GROUP BY many"
near 23000 25000 "SELECT id, sum(a) FROM fx_est GROUP BY id"
near 350 1400 "SELECT few, a, count(*) FROM fx_est GROUP BY few, a"
near 3000 12000 "SELECT x.many, count(*) FROM fx_est x JOIN fx_est y ON x.id = y.id GROUP BY x.many"
one=$(estimate cost "SELECT sum(a) FROM fx_est" 'Custom Scan (FX')
five=$(estimate cost "SELECT sum(a), max(id), max(many), max(b), max(c) FROM fx_est" 'Custom Scan (FX')
rows=$(estimate cost "SELECT sum(a) FROM fx_est HAVING count(*) > 0" 'Aggregate')
((0 < one && one < five && five < rows)) || { echo "costs: $one, $five, $rows"; exit 1; }
by_id="SELECT id, sum(a) FROM fx_est GROUP BY id"
n=$(estimate rows "$by_id ORDER BY 2" 'Sort')
((n >= 23000)) || { echo "a sort of $n rows"; exit 1; }
fits=$(estimate cost "$by_id" 'Custom Scan (FX')
spills=$(PGOPTIONS='-c work_mem=64kB' estimate cost "$by_id" 'Custom Scan (FX')
((fits < spills)) || { echo "costs: $fits in memory, $spills with a spill"; exit 1; }

# 12. An aggregate on fx does not read the _id files (ISSUE 2.19).
# 1. Keep the answers of an aggregate, one with a key, and a join.
# 2. Remove every _id file of the server's column store tables: no
#    statement after this part may need one.
# 3. The three give the same answers.
# 4. PostgreSQL's executor, which a HAVING calls for, fails: the files
#    are gone, and its scan gives each row's _id.
no_ids=("SELECT count(*), sum(a), max(b) FROM fx_est"
  "SELECT few, sum(a) FROM fx_est GROUP BY few ORDER BY 1"
  "SELECT count(*) FROM fx_est x JOIN fx_est y ON x.id = y.id")
for _ in $(seq 300); do
  [[ $(batches "SELECT count(a) FROM fx_est") -ge 2 ]] && break
  sleep 0.1
done
for stmt in "${no_ids[@]}"; do q -c "$stmt"; done > "$work/ids.before"
[[ -n $(find "$work/data" -path '*/colstore/*' -type f -name '*.id' -print -delete) ]]
for stmt in "${no_ids[@]}"; do q -c "$stmt"; done > "$work/ids.after"
diff -u "$work/ids.before" "$work/ids.after"
if q -c "SELECT sum(a) FROM fx_est HAVING count(*) > 0" > /dev/null; then
  echo "a row scan did not need the _id files"
  exit 1
fi

# 13. EXPLAIN ANALYZE shows the rows through each operator of fx, and what it
#     spilled (ISSUE 7.15).
# 1. Explain a GROUP BY with a filter: the rows read less those the filter
#    dropped are the rows that pass on the row store twin, and the groups
#    are its groups. An aggregate with no key shows no groups.
# 2. Explain a join with a filter on each table: the rows of each side, of
#    the join and of the filters are the counts of the row store twins.
# 3. Explain an aggregate that fits in memory: no spill is shown in text, and
#    a depth of 0 in JSON.
# 4. Explain it with little memory: the same rows and groups, and a spill
#    whose size is that of fx's files in the log.
# 5. Explain a join that spills, and with memory for all: the same rows, and
#    the spill of the join only in the first.
analyze() { # settings, statement: its plan, run
  q -c "$1 EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) $2"
}
shown() { # label: its number in the plan of stdin, or none
  sed -n "s/^ *$1: \([0-9]*\).*/\1/p"
}
is() { # label, number, plan: the plan shows the number
  local n
  n=$(shown "$1" <<< "$3")
  [[ $n == "$2" ]] || { echo "$1: '$n', not '$2' in"; echo "$3"; exit 1; }
}
# 1.
by_x="GROUP BY x"
plan=$(analyze "" "SELECT x, count(*), sum(id) FROM fx_rows WHERE x < 3000 $by_x")
read_n=$(shown 'FX rows read' <<< "$plan")
cut_n=$(shown 'FX rows removed by filter' <<< "$plan")
[[ $((read_n - cut_n)) -eq $(q -c "SELECT count(*) FROM rs_rows WHERE x < 3000") ]]
is 'FX groups' "$(q -c "SELECT count(DISTINCT x) FROM rs_rows WHERE x < 3000")" "$plan"
plan=$(analyze "" "SELECT count(*), sum(x) FROM fx_rows")
is 'FX rows read' "$(q -c "SELECT count(*) FROM rs_rows")" "$plan"
is 'FX rows removed by filter' 0 "$plan"
is 'FX groups' '' "$plan"
# 2.
on="ON fx_ja.k = fx_jb.k WHERE fx_ja.v >= 0 AND fx_jb.g < 3"
plan=$(analyze "" "SELECT g, count(*), sum(v) FROM fx_ja JOIN fx_jb $on GROUP BY g")
ja=$(q -c "SELECT count(*) FROM rs_ja WHERE v >= 0")
jb=$(q -c "SELECT count(*) FROM rs_jb WHERE g < 3")
both=$(q -c "SELECT (SELECT count(*) FROM rs_ja) + (SELECT count(*) FROM rs_jb)")
is 'FX probe rows' "$ja" "$plan"
is 'FX build rows' "$jb" "$plan"
is 'FX rows removed by filter' "$((both - ja - jb))" "$plan"
is 'FX joined rows' "$(q -c "SELECT count(*) FROM rs_ja JOIN rs_jb ${on//fx_/rs_}")" "$plan"
is 'FX groups' 3 "$plan"
# 3.
stmt="SELECT x, count(*), sum(id) FROM fx_rows $by_x"
fits=$(analyze "" "$stmt")
is 'FX aggregate spill depth' '' "$fits"
json=$(q -c "EXPLAIN (ANALYZE, COSTS OFF, FORMAT JSON) $stmt")
grep -q '"FX aggregate spill depth": 0' <<< "$json"
# 4. The log's lines of this statement alone: the sizes of fx's files.
before=$(wc -l < "$work/server.log")
plan=$(analyze "SET work_mem = '64kB'; SET log_temp_files = 0;" "$stmt")
bytes=$(tail -n "+$((before + 1))" "$work/server.log" |
  sed -n 's/.*temporary file: path .*pgsql_tmp-.*size \([0-9]*\).*/\1/p' |
  awk '{ n += $1 } END { printf "%d", n }')
((bytes > 0))
is 'FX aggregate spill size' "$(((bytes + 1023) / 1024))" "$plan"
for label in 'FX rows read' 'FX groups'; do
  is "$label" "$(shown "$label" <<< "$fits")" "$plan"
done
(($(shown 'FX aggregate spilled rows' <<< "$plan") > 0))
(($(shown 'FX aggregate spill depth' <<< "$plan") > 0))
# 5.
stmt="SELECT count(*) FROM fx_est x JOIN fx_est y ON x.id = y.id"
fits=$(analyze "" "$stmt")
plan=$(analyze "SET work_mem = '64kB';" "$stmt")
for p in "$fits" "$plan"; do
  is 'FX probe rows' 24000 "$p"
  is 'FX build rows' 24000 "$p"
  is 'FX joined rows' 24000 "$p"
  is 'FX aggregate spill depth' '' "$p"
done
is 'FX join spill depth' '' "$fits"
(($(shown 'FX join spill depth' <<< "$plan") > 0))
(($(shown 'FX join spilled rows' <<< "$plan") > 0))

echo "fx_scan: PASSED"
