#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify the planner's row estimate of a table follows its growth between two
# ANALYZE runs, for a column store table and for a row store table (dg
# issue 36).
#
# 1. Make a column store table and a row store twin of 100,000 rows, and
#    analyze both.
# 2. Insert 5,000 rows, then 7,000 more, with no ANALYZE between, and read
#    the estimate of each table after each step. Do it by a bulk load, and
#    again, with ON CONFLICT DO NOTHING, which loads no rows in bulk: the
#    rows then wait in the delta store, whose bytes are not compressed.
# 3. Confirm each estimate is within 3% of the true row count.
# 4. Delete a tenth of the rows, then more, up to six tenths, and confirm
#    no estimate has grown past the rows inserted.
# 5. Analyze again, and confirm each estimate is the true row count.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
digres=${DIGRES:-$root/dg/build/digres}
psql=$root/ext/pg18.6/install/bin/psql
mkdir -p "$root/bench/build/estimate-drift"
work=$(mktemp -d "$root/bench/build/estimate-drift/test.XXXXXX")
socket=$(mktemp -d /tmp/estimate-drift.XXXXXX)
export TMPDIR=$work PGHOST=$socket PGDATABASE=postgres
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
trap 'tail -n 20 "$work"/{init,server}.log 2>/dev/null || true' ERR

"$digres" --init "$work/data" > "$work/init.log" 2>&1
"$digres" -D "$work/data" -k "$socket" -h '' > "$work/server.log" 2>&1 &
server=$!
for _ in $(seq 100); do
  if grep -q 'ready to accept connections' "$work/server.log"; then break; fi
  sleep 0.1
done
grep -q 'ready to accept connections' "$work/server.log"

q() { "$psql" -XAtq -v ON_ERROR_STOP=1 "$@"; }
# The planner's estimate of a table, from a session of its own: a session
# keeps an estimate for 10 seconds.
estimate() { # table
  q -c "EXPLAIN SELECT * FROM $1" | sed -n 's/.*rows=\([0-9]*\) .*/\1/p' | head -n 1
}
# Whether estimate $1 is within 3% of the true count $2.
near() {
  (( $1 * 100 >= $2 * 97 && $1 * 100 <= $2 * 103 ))
}

# 1. The rows of a table, as the issue's table has them.
make_rows() { # first last
  echo "SELECT i AS id, i/1000 AS clust, (random()*1000000)::int AS uni,
        CASE WHEN random() < 0.1 THEN 1
             ELSE (random()*1000)::int + 2 END AS skew,
        CASE WHEN random() < 0.25 THEN NULL ELSE i%7 END AS nul,
        'v'||(i%500) AS txt
        FROM generate_series($1, $2) i"
}
# The estimate of a table is near the true rows, or the test stops.
expect_near() { # table rows what
  local got
  got=$(estimate "$1")
  near "$got" "$2" || { echo "$1 $3: estimate $got, rows $2"; exit 1; }
}

# The estimate of a table is at most $2, or the test stops.
expect_below() { # table limit what
  local got
  got=$(estimate "$1")
  (( got <= $2 )) || { echo "$1 $3: estimate $got, limit $2"; exit 1; }
}

# The steps for the two kinds of table, with the inserts as the tail of the
# INSERT says: none, a bulk load, or ON CONFLICT DO NOTHING, which is not.
check() { # name tail
  local c=$1_col r=$1_row tail=$2
  q -c "CREATE TABLE $c WITH (storage = columnar) AS $(make_rows 1 100000)"
  q -c "CREATE TABLE $r AS $(make_rows 1 100000)"
  q -c "ANALYZE $c" -c "ANALYZE $r"
  expect_near $c 100000 "after analyze"
  expect_near $r 100000 "after analyze"
  # 2. and 3.
  q -c "INSERT INTO $c $(make_rows 100001 105000) $tail"
  q -c "INSERT INTO $r $(make_rows 100001 105000) $tail"
  expect_near $c 105000 "after 5,000 inserts"
  expect_near $r 105000 "after 5,000 inserts"
  q -c "INSERT INTO $c $(make_rows 105001 112000) $tail"
  q -c "INSERT INTO $r $(make_rows 105001 112000) $tail"
  expect_near $c 112000 "after 12,000 inserts"
  expect_near $r 112000 "after 12,000 inserts"
  # 4. A delete is not seen until the next analyze, but it does not make
  # the estimate grow: it stays below the rows inserted.
  q -c "DELETE FROM $c WHERE id % 10 = 0" -c "DELETE FROM $r WHERE id % 10 = 0"
  expect_below $c 114500 "after a delete of a tenth"
  expect_below $r 114500 "after a delete of a tenth"
  q -c "DELETE FROM $c WHERE id % 10 < 6" -c "DELETE FROM $r WHERE id % 10 < 6"
  expect_below $c 114500 "after a delete of six tenths"
  expect_below $r 114500 "after a delete of six tenths"
  # 5.
  q -c "ANALYZE $c" -c "ANALYZE $r"
  expect_near $c 44800 "after the last analyze"
  expect_near $r 44800 "after the last analyze"
}
check bulk ""
check delta "ON CONFLICT DO NOTHING"

# The estimate after rolled back inserts (dg issue 44): the ids they drew and
# the bytes they wrote are not rows.
# 1. Make a column store table of sealed row groups, a column store table of
#    delta rows only, and a row store table, and analyze each.
# 2. In a transaction that rolls back, insert 50,000 rows into each, once and
#    again: the estimate stays near the rows analyzed.
# 3. Insert 5,000 rows in a transaction, 30,000 more in a savepoint that rolls
#    back, and commit: the estimate is near 5,000 over the rows analyzed.
# 4. Insert rows by a statement that fails at its last row: the estimate has
#    not grown.
check_rollback() {
  local sealed=rb_sealed delta=rb_delta row=rb_row t
  # 1.
  q -c "CREATE TABLE $sealed (id int) WITH (storage = columnar)"
  q -c "INSERT INTO $sealed SELECT i FROM generate_series(1, 20000) i"
  q -c "CREATE TABLE $delta (id int) WITH (storage = columnar)"
  q -c "INSERT INTO $delta SELECT i FROM generate_series(1, 100) i ON CONFLICT DO NOTHING"
  q -c "CREATE TABLE $row (id int)"
  q -c "INSERT INTO $row SELECT i FROM generate_series(1, 20000) i"
  q -c "ANALYZE $sealed" -c "ANALYZE $delta" -c "ANALYZE $row"
  # 2.
  for t in $sealed $delta $row; do
    q -c "BEGIN" -c "INSERT INTO $t SELECT i FROM generate_series(100001, 150000) i ON CONFLICT DO NOTHING" -c "ROLLBACK"
    q -c "BEGIN" -c "INSERT INTO $t SELECT i FROM generate_series(100001, 150000) i" -c "ROLLBACK"
  done
  expect_near $sealed 20000 "after rolled back inserts"
  expect_near $delta 100 "after rolled back inserts"
  expect_near $row 20000 "after rolled back inserts"
  # 3.
  for t in $sealed $row; do
    q -c "BEGIN" -c "INSERT INTO $t SELECT i FROM generate_series(200001, 205000) i ON CONFLICT DO NOTHING" \
      -c "SAVEPOINT s" -c "INSERT INTO $t SELECT i FROM generate_series(300001, 330000) i ON CONFLICT DO NOTHING" \
      -c "ROLLBACK TO s" -c "COMMIT"
  done
  expect_near $sealed 25000 "after a savepoint rolled back"
  expect_near $row 25000 "after a savepoint rolled back"
  # 4. A failure at the last row: the divisor is 0 there, and not before.
  for t in $sealed $row; do
    q -c "INSERT INTO $t SELECT i / (440000 - i) FROM generate_series(400001, 440000) i" > /dev/null 2>&1 || true
  done
  expect_near $sealed 25000 "after a failed insert"
  expect_near $row 25000 "after a failed insert"
}
check_rollback

echo "estimate_drift: PASSED ($work)"
