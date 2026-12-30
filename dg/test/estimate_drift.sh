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
# 5. Analyze again, and confirm the row store's estimate is within 3% of the
#    true row count, and the column store's comes within 8%, once the sealer
#    has compacted the row groups: until then it is no less than four fifths
#    of the rows sealed, the deleted ones counted (dg issue 80).
# Then the estimates of values and ranges of a clustered column, and
# ANALYZE of rows too wide for a tuple: see each one's own steps below.
# The ranges and the wide rows need a debug sm's row groups, and a
# release sm skips them.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
digres=${DIGRES:-$root/dg/build/digres}
# A release sm's row groups are full at 10,000 rows or 128 MiB, a debug
# one's at 1,000 or 1 MiB (sm/sm3/src/colstore/colstore.h). The checks
# that need the debug sizes are skipped on a release sm (ISSUE.md 1.22).
release_sm=0
grep -q '^sm .*-DNDEBUG' <<< "$("$digres" --build)" && release_sm=1
psql=$root/ext/pg18.6/install/bin/psql
mkdir -p "$root/bench/build/estimate-drift"
work=$(mktemp -d "$root/bench/build/estimate-drift/test.XXXXXX")
socket=$(mktemp -d /tmp/estimate-drift.XXXXXX)
export TMPDIR=$work PGHOST=$socket PGDATABASE=postgres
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
trap 'tail -n 20 "$work"/{init,server}.log 2>/dev/null || true' ERR

"$digres" --init "$work/data" > "$work/init.log" 2>&1
"$digres" -D "$work/data" -k "$socket" -h '' > "$work/server.log" 2>&1 &
server=$!
for _ in $(seq 300); do
  if grep -q 'ready to accept connections' "$work/server.log"; then break; fi
  kill -0 "$server" 2> /dev/null || break
  sleep 0.1
done
grep -q 'ready to accept connections' "$work/server.log"

q() { "$psql" -XAtq -v ON_ERROR_STOP=1 "$@"; }
# The planner's estimate of a table, from a session of its own: a session
# keeps an estimate for 10 seconds.
estimate() { # table
  q -c "EXPLAIN SELECT * FROM $1" | sed -n 's/.*rows=\([0-9]*\) .*/\1/p' | head -n 1
}
# Whether estimate $1 is within $3 percent of the true count $2.
near() {
  (( $1 * 100 >= $2 * (100 - $3) && $1 * 100 <= $2 * (100 + $3) ))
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
# The estimate of a table is within 3% of the true rows, or the test stops.
expect_near() { # table rows what
  local got
  got=$(estimate "$1")
  near "$got" "$2" 3 || { echo "$1 $3: estimate $got, rows $2"; exit 1; }
}

# The estimate of a table comes within 8% of the true rows, in thirty seconds
# at most, or the test stops. A scan queues again a compaction that gave up.
expect_settled() { # table rows what
  local got
  for _ in $(seq 60); do
    got=$(estimate "$1")
    near "$got" "$2" 8 && return 0
    q -c "SELECT count(*) FROM $1" > /dev/null
    sleep 0.5
  done
  echo "$1 $3: estimate $got, rows $2"
  exit 1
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
  expect_settled $c 44800 "after the last analyze"
  expect_near $r 44800 "after the last analyze"
}
check bulk ""
check delta "ON CONFLICT DO NOTHING"

# Verify ANALYZE counts the distinct values of every row group, and samples
# each: a sample of some of them sees a clustered column's values many
# times, and takes the values it saw for all there are (dg issue 37).
# 1. Make a column store table of 300,000 rows, 300 row groups of a debug
#    build, and analyze it. clust = id / 20 has 15,001 values of 20 rows,
#    50 a row group. r is shuffled: 50,000 values of 6 rows.
# 2. The estimate of the rows of clust = -1 is within 10 and 40, near the
#    20 of a value: the sample alone gives 60. No row has -1, so it is never
#    one of the most common values, whose estimate is the sample's share of
#    the rows, and is planned as any other value is (dg issue 79).
# 3. The estimate of the rows of r = -1, which no row has either, is within
#    3 and 12, near the 6 of a value: a value in many row groups counts
#    once.
# 4. skew is 0 in every even row and g in each odd one, 150,001 values.
#    The estimate of the rows of skew = 12345 is at most 3, near its 1:
#    the row groups' sketches count them, where the sample alone gives far
#    fewer (dg issue 53).
# 5. The estimate of each of 20 ranges of id, of 3,000 rows each, is within
#    40% of them: no row group is a gap in the histogram (dg issue 96).
q -c "CREATE TABLE clustered (id int NOT NULL, clust int, r int, skew int) WITH (storage = columnar)"
q -c "INSERT INTO clustered SELECT g, g / 20, ((g::bigint * 7919) % 50000)::int, CASE WHEN g % 2 = 0 THEN 0 ELSE g END FROM generate_series(1, 300000) g"
q -c "ANALYZE clustered"
plan_rows() { # statement
  q -c "EXPLAIN $1" | sed -n 's/.*rows=\([0-9]*\) .*/\1/p' | head -n 1
}
got=$(plan_rows "SELECT * FROM clustered WHERE clust = -1")
(( got >= 10 && got <= 40 )) || { echo "clust = -1: estimate $got, rows of a value 20"; exit 1; }
got=$(plan_rows "SELECT * FROM clustered WHERE r = -1")
(( got >= 3 && got <= 12 )) || { echo "r = -1: estimate $got, rows of a value 6"; exit 1; }
got=$(plan_rows "SELECT * FROM clustered WHERE skew = 12345")
(( got >= 1 && got <= 3 )) || { echo "skew = 12345: estimate $got, rows 1"; exit 1; }
# The ranges and the wide rows need a debug sm's row groups: a release
# sm's 30 row groups of this table sample 900 rows, 9 for a range, and
# the 32 wide rows fill no row group.
if (( release_sm )); then
  echo "estimate_drift: PASSED, the ranges and the wide rows skipped on a release sm"
  exit 0
fi
for lo in $(seq 5000 14500 280500); do
  got=$(plan_rows "SELECT * FROM clustered WHERE id >= $lo AND id < $((lo + 3000))")
  near "$got" 3000 40 || { echo "id from $lo: estimate $got, rows 3000"; exit 1; }
done

# Verify ANALYZE samples a column store table whose rows are too wide for
# a tuple, though each value fits in place (dg issue 99).
# 1. Load 32 rows of 40 values of 1,800 bytes: 72,000 bytes a row, past a
#    tuple's 65,535. A debug build's row groups are full at about 14 of
#    them, and each stores some for ANALYZE.
# 2. ANALYZE, and confirm each of the 40 columns has a width of 1,800
#    bytes or more.
q -c "CREATE TABLE wide (c1 text, c2 text, c3 text, c4 text, c5 text, c6 text, c7 text, c8 text, c9 text, c10 text, c11 text, c12 text, c13 text, c14 text, c15 text, c16 text, c17 text, c18 text, c19 text, c20 text, c21 text, c22 text, c23 text, c24 text, c25 text, c26 text, c27 text, c28 text, c29 text, c30 text, c31 text, c32 text, c33 text, c34 text, c35 text, c36 text, c37 text, c38 text, c39 text, c40 text) WITH (storage = columnar)"
q -c "INSERT INTO wide SELECT r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r, r FROM (SELECT left((SELECT string_agg(md5(g || ':' || k), '') FROM generate_series(1, 57) k), 1800) r FROM generate_series(1, 32) g) s"
q -c "ANALYZE wide"
got=$(q -c "SELECT count(*) || ' ' || (min(avg_width) >= 1800) FROM pg_stats('wide')")
[[ $got == "40 true" ]] || { echo "wide: columns and widths $got, want 40 true"; exit 1; }

echo "estimate_drift: PASSED"
