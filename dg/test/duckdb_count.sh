#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that DuckDB counts the same visible colstore rows as digres.
# 1. Load sealed and delta rows with nulls, then change sealed rows.
# 2. Compare the two implementations and the exact sm match count.
# 3. Verify row-store scans and unsupported quals stay on PostgreSQL.
# 4. Verify all paths see an uncommitted update and its rollback.
# 5. Verify that a repeatable read keeps its view across a commit.
# 6. Count with different bounds from concurrent sessions.
# 7. Check dictionary codes and missing values in sealed groups.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
digres=${DIGRES:-$root/dg/build/digres-duckdb}
psql=$root/ext/pg18.6/install/bin/psql
mkdir -p "$root/bench/build/fx-duckdb"
work=$(mktemp -d "$root/bench/build/fx-duckdb/test.XXXXXX")
socket=$(mktemp -d /tmp/fx-count.XXXXXX)
export TMPDIR=$work PGHOST=$socket PGDATABASE=postgres
export PATH=$root/ext/pg18.6/install/bin:$PATH
server=
cleanup() {
  if [[ -n $server ]]; then
    kill -TERM "$server" 2>/dev/null || true
    wait "$server" || true
  fi
  rmdir "$socket"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'tail -n 20 "$work"/{init,server,psql}.log 2>/dev/null || true' ERR

"$digres" --init "$work/data" > "$work/init.log" 2>&1
"$digres" -D "$work/data" -k "$socket" -h '' > "$work/server.log" 2>&1 &
server=$!
for _ in $(seq 100); do
  if grep -q 'ready to accept connections' "$work/server.log"; then break; fi
  sleep 0.1
done
grep -q 'ready to accept connections' "$work/server.log"

"$psql" -XAtq -v ON_ERROR_STOP=1 -h "$socket" -d postgres \
  > "$work/actual" 2> "$work/psql.log" <<'SQL'
CREATE TABLE fx_rows (id int, x int) WITH (storage = columnar);
INSERT INTO fx_rows
SELECT i, CASE WHEN i % 10 = 0 THEN NULL ELSE i END
FROM generate_series(1, 24000) AS src(i);
DELETE FROM fx_rows WHERE id = 1;
UPDATE fx_rows SET x = 25000 WHERE id = 2;
INSERT INTO fx_rows VALUES (24001, -1);
CREATE TABLE fx_delta (x int) WITH (storage = columnar);
INSERT INTO fx_delta VALUES (NULL), (-1), (1), (1), (5);
CREATE TABLE fx_row_store (x int);
INSERT INTO fx_row_store VALUES (NULL), (1);

SET digres.duckdb_count = 'off';
SELECT count(*) FROM fx_rows WHERE x < 20000;
SELECT count(*) FROM fx_delta WHERE x < 2;

SET digres.duckdb_count = 'sm';
EXPLAIN (COSTS OFF) SELECT count(*) FROM fx_rows WHERE x < 20000;
SELECT count(*) FROM fx_rows WHERE x < 20000;
SELECT count(*) FROM fx_delta WHERE x < 2;
SELECT count(*) FROM fx_rows WHERE x < -1;

SET digres.duckdb_count = 'on';
EXPLAIN (COSTS OFF) SELECT count(*) FROM fx_rows WHERE x < 20000;
SELECT count(*) FROM fx_rows WHERE x < 20000;
SELECT count(*) FROM fx_delta WHERE x < 2;
SELECT count(*) FROM fx_rows WHERE x < -1;
EXPLAIN (COSTS OFF) SELECT count(*) FROM fx_row_store WHERE x < 2;
EXPLAIN (COSTS OFF) SELECT count(*) FROM fx_delta WHERE x <= 2;
SELECT count(*) FROM fx_row_store WHERE x < 2;

BEGIN;
UPDATE fx_delta SET x = 4 WHERE x = 1;
SELECT count(*) FROM fx_delta WHERE x < 2;
SET LOCAL digres.duckdb_count = 'sm';
SELECT count(*) FROM fx_delta WHERE x < 2;
SET LOCAL digres.duckdb_count = 'off';
SELECT count(*) FROM fx_delta WHERE x < 2;
ROLLBACK;
SELECT count(*) FROM fx_delta WHERE x < 2;

BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT count(*) FROM fx_delta WHERE x < 2;
\! psql -Xq -v ON_ERROR_STOP=1 -c 'UPDATE fx_delta SET x = 5 WHERE x = 1'
SELECT count(*) FROM fx_delta WHERE x < 2;
COMMIT;
SELECT count(*) FROM fx_delta WHERE x < 2;

CREATE TABLE fx_dict (id int, x int) WITH (storage = columnar);
INSERT INTO fx_dict
SELECT i, CASE WHEN i % 5 = 0 THEN NULL
               WHEN i % 2 = 0 THEN -2147483647 ELSE 2147483647 END
FROM generate_series(1, 24030) AS src(i);
DELETE FROM fx_dict WHERE id = 2;
UPDATE fx_dict SET x = -1001 WHERE id = 3;
ALTER TABLE fx_dict ADD COLUMN added int DEFAULT -3;
ALTER TABLE fx_dict ADD COLUMN absent int;
SET digres.duckdb_count = 'off';
SELECT count(*) FROM fx_dict WHERE x < 0;
SELECT count(*) FROM fx_dict WHERE added < 0;
SELECT count(*) FROM fx_dict WHERE absent < 0;
SET digres.duckdb_count = 'on';
SELECT count(*) FROM fx_dict WHERE x < 0;
SELECT count(*) FROM fx_dict WHERE added < 0;
SELECT count(*) FROM fx_dict WHERE absent < 0;
SQL

grep -xE '[0-9]+' "$work/actual" > "$work/counts"
diff -u "$work/counts" - <<'EXPECTED'
17999
3
17999
3
0
17999
3
0
1
1
1
1
3
3
3
1
9612
24029
0
9612
24029
0
EXPECTED
[[ $(grep -cE '^Custom Scan \(DuckDB colstore count\)' "$work/actual") == 1 ]]
[[ $(grep -cE '^Custom Scan \(sm colstore count\)' "$work/actual") == 1 ]]
[[ $(grep -cE '^Aggregate$' "$work/actual") == 2 ]]

pids=()
for bound in -1 0 2 20000; do
  "$psql" -XAtq -v ON_ERROR_STOP=1 -c "SET digres.duckdb_count = 'on'" \
    -c "SELECT count(*) FROM fx_rows WHERE x < $bound" \
    > "$work/concurrent-$bound" 2>> "$work/psql.log" &
  pids+=("$!")
done
for pid in "${pids[@]}"; do wait "$pid"; done
[[ $(cat "$work/concurrent--1") == 0 ]]
[[ $(cat "$work/concurrent-0") == 1 ]]
[[ $(cat "$work/concurrent-2") == 1 ]]
[[ $(cat "$work/concurrent-20000") == 17999 ]]
echo "duckdb_count: PASSED ($work)"
