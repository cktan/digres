#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a scan a failed query leaves open leaves no memory behind
# (dg issues 35 and 41): the server runs under valgrind, and its report of
# the memory definitely lost has no read batch of an LSM index scan in it,
# and no cursor of a scan.
#
# 1. Start the server under valgrind.
# 2. Run an index scan that reads rows ahead, and make it fail, in a
#    transaction of its own, with a savepoint that rolls back, with one
#    that commits, and in a cursor fetched inside a subtransaction that
#    fails.
# 3. Make a scan of each kind fail: a sequential scan of a row store, a
#    primary key and a column store table; a scan of the primary key, of an
#    LSM index and of a tree index; a bitmap scan and an index only scan;
#    and a sequential scan in a savepoint that rolls back; and the inner
#    scan of a cursor's nested loop, which begins again inside a savepoint
#    that rolls back, a sequential and an index scan; and a cursor made in
#    a savepoint that is released, then read in one that rolls back.
# 4. Read on in a cursor whose table handle was closed for every other use
#    (dg issue 46): by a foreign key's DDL, also in a savepoint that rolls
#    back; by the rollback of the savepoint its scan opened the table in;
#    and make such a cursor fail in a savepoint.
# 5. Stop the server, which writes valgrind's report.
# 6. Confirm the report has no batch_iter_new, no cursor a scan opened and
#    no table handle in it, and no invalid access.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
digres=${DIGRES:-$root/dg/build/digres}
psql=$root/ext/pg18.6/install/bin/psql
if ! command -v valgrind > /dev/null; then
  echo "leaks: SKIPPED (no valgrind)"
  exit 0
fi
mkdir -p "$root/bench/build/leaks"
work=$(mktemp -d "$root/bench/build/leaks/test.XXXXXX")
socket=$(mktemp -d /tmp/leaks.XXXXXX)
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
# 1. valgrind slows the server: the wait for it is long.
valgrind --leak-check=full --show-leak-kinds=definite --num-callers=25 \
  --log-file="$work/valgrind.log" \
  "$digres" -D "$work/data" -k "$socket" -h '' > "$work/server.log" 2>&1 &
server=$!
for _ in $(seq 600); do
  if grep -q 'ready to accept connections' "$work/server.log"; then break; fi
  sleep 0.2
done
grep -q 'ready to accept connections' "$work/server.log"

# 2. Errors are expected: the statements go on after each.
"$psql" -Xq -v ON_ERROR_STOP=0 > "$work/psql.log" 2>&1 <<'SQL'
CREATE TABLE leak_batch (id int PRIMARY KEY, k int, payload int);
INSERT INTO leak_batch SELECT i, 1, i FROM generate_series(1, 100) AS i;
CREATE INDEX leak_batch_k ON leak_batch (k);
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT sum(payload) FROM leak_batch WHERE k = 1;
SELECT sum(100 / (payload - 10)) FROM leak_batch WHERE k = 1;
SELECT sum(payload) FROM leak_batch WHERE k = 1;
BEGIN;
SAVEPOINT s1;
SELECT sum(100 / (payload - 10)) FROM leak_batch WHERE k = 1;
ROLLBACK TO s1;
SELECT sum(payload) FROM leak_batch WHERE k = 1;
COMMIT;
BEGIN;
SAVEPOINT s1;
SELECT sum(payload) FROM leak_batch WHERE k = 1;
RELEASE s1;
SAVEPOINT s2;
SELECT sum(100 / (payload - 10)) FROM leak_batch WHERE k = 1;
ROLLBACK TO s2;
COMMIT;
BEGIN;
DECLARE c CURSOR FOR SELECT payload FROM leak_batch WHERE k = 1 ORDER BY id;
FETCH 3 FROM c;
SAVEPOINT s;
FETCH 20 FROM c;
SELECT 1/0;
ROLLBACK TO s;
FETCH 5 FROM c;
CLOSE c;
COMMIT;
SELECT sum(payload) FROM leak_batch WHERE k = 1;
-- 3. A scan of each kind.
CREATE TABLE leak_row (id int, k int, payload int);
INSERT INTO leak_row SELECT i, 1, i FROM generate_series(1, 100) AS i;
CREATE TABLE leak_col (id int, k int, payload int) WITH (storage = columnar);
INSERT INTO leak_col SELECT i, 1, i FROM generate_series(1, 100) AS i;
CREATE TABLE leak_pk (id int PRIMARY KEY, k int, payload int);
INSERT INTO leak_pk SELECT i, 1, i FROM generate_series(1, 100) AS i;
CREATE INDEX leak_pk_lsm ON leak_pk USING lsm (k);
CREATE INDEX leak_pk_tree ON leak_pk USING btree (payload);
SET enable_indexscan = off;
SET enable_indexonlyscan = off;
SET enable_bitmapscan = off;
SELECT sum(100 / (payload - 10)) FROM leak_row;
SELECT sum(100 / (payload - 10)) FROM leak_pk;
SELECT sum(100 / (payload - 10)) FROM leak_col;
RESET enable_indexscan;
RESET enable_indexonlyscan;
RESET enable_bitmapscan;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT sum(100 / (payload - 10)) FROM leak_pk WHERE id > 0;
SELECT sum(100 / (payload - 10)) FROM leak_pk WHERE k = 1;
SELECT sum(100 / (payload - 10)) FROM leak_pk WHERE payload > 0;
RESET enable_bitmapscan;
SET enable_indexscan = off;
SELECT sum(100 / (payload - 10)) FROM leak_pk WHERE k = 1;
RESET enable_indexscan;
SET enable_indexscan = off;
SET enable_bitmapscan = off;
SELECT sum(100 / (k - 1)) FROM leak_pk WHERE k = 1;
RESET ALL;
BEGIN;
SAVEPOINT s;
SELECT sum(100 / (payload - 10)) FROM leak_row;
ROLLBACK TO s;
SELECT count(*) FROM leak_row;
COMMIT;
-- A cursor's inner scan begins again at its first row after a rescan, in
-- a savepoint that rolls back, and lives on in the cursor.
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_material = off;
BEGIN;
DECLARE c CURSOR FOR SELECT x.id FROM leak_row x JOIN leak_row y
  ON x.id = y.id WHERE x.id <= 3;
FETCH 1 FROM c;
SAVEPOINT s;
FETCH 1 FROM c;
ROLLBACK TO s;
FETCH 1 FROM c;
ROLLBACK;
SET enable_seqscan = off;
BEGIN;
DECLARE c CURSOR FOR SELECT x.id, y.payload FROM leak_row x JOIN leak_pk y
  ON y.k = x.k WHERE x.id <= 3 ORDER BY x.id;
FETCH 1 FROM c;
SAVEPOINT s;
FETCH 50 FROM c;
ROLLBACK TO s;
FETCH 1 FROM c;
CLOSE c;
COMMIT;
RESET ALL;
-- A cursor made in a savepoint that is released belongs to the parent: the
-- read batch and the cursor it opens after that are not freed by the
-- rollback of a later savepoint (dg issue 43).
SET enable_seqscan = off;
SET enable_bitmapscan = off;
BEGIN;
SAVEPOINT s1;
DECLARE c CURSOR FOR SELECT payload FROM leak_batch WHERE k = 1 ORDER BY id;
RELEASE s1;
SAVEPOINT s2;
FETCH 40 FROM c;
ROLLBACK TO s2;
FETCH 5 FROM c;
CLOSE c;
COMMIT;
BEGIN;
SAVEPOINT s1;
DECLARE c CURSOR FOR SELECT x.id, y.payload FROM leak_row x JOIN leak_pk y
  ON y.k = x.k WHERE x.id <= 3 ORDER BY x.id;
RELEASE s1;
SAVEPOINT s2;
FETCH 50 FROM c;
ROLLBACK TO s2;
FETCH 1 FROM c;
CLOSE c;
COMMIT;
RESET ALL;
SELECT count(*) FROM leak_row;
-- 4. Each cursor reads its last 3 rows from the handle it began with.
CREATE TABLE leak_par (id int PRIMARY KEY, k int, payload int);
INSERT INTO leak_par SELECT i, 1, i FROM generate_series(1, 100) AS i;
CREATE INDEX leak_par_k ON leak_par (k);
SET enable_seqscan = off;
SET enable_bitmapscan = off;
BEGIN;
DECLARE c CURSOR FOR SELECT payload AS kept FROM leak_par WHERE k = 1;
FETCH 2 FROM c;
CREATE TABLE leak_child1 (p int REFERENCES leak_par);
MOVE 95 IN c;
FETCH ALL FROM c;
COMMIT;
BEGIN;
DECLARE c CURSOR FOR SELECT payload AS kept FROM leak_par WHERE k = 1;
SAVEPOINT s;
CREATE TABLE leak_child2 (p int REFERENCES leak_par);
FETCH 2 FROM c;
ROLLBACK TO s;
SELECT count(*) FROM leak_par WHERE id < 3;
MOVE 95 IN c;
FETCH ALL FROM c;
CLOSE c;
COMMIT;
CREATE TEMP TABLE leak_tmp (id int PRIMARY KEY, payload int);
INSERT INTO leak_tmp SELECT i, i FROM generate_series(1, 100) AS i;
BEGIN;
DECLARE c CURSOR FOR SELECT payload AS kept FROM leak_tmp
  WHERE id = ANY ((SELECT array_agg(i) FROM generate_series(1, 100) i)::int[]);
SAVEPOINT s;
CREATE TEMP TABLE leak_child4 (p int REFERENCES leak_tmp);
FETCH 2 FROM c;
ROLLBACK TO s;
MOVE 95 IN c;
FETCH ALL FROM c;
COMMIT;
BEGIN;
DECLARE c CURSOR FOR SELECT 100 / (payload - 50) FROM leak_par WHERE k = 1;
FETCH 2 FROM c;
SAVEPOINT s;
CREATE TABLE leak_child3 (p int REFERENCES leak_par);
MOVE 95 IN c;
ROLLBACK TO s;
SELECT count(*) FROM leak_par WHERE id < 3;
COMMIT;
RESET ALL;
SQL
[[ $(grep -c 'division by zero' "$work/psql.log") -eq 14 ]]
[[ $(grep -c ' 5050' "$work/psql.log") -ge 5 ]]
# The three cursors of step 4 that read to their end: rows 98 and 99 of each.
[[ $(grep -cE '^ +(98|99)$' "$work/psql.log") -eq 6 ]]

# 5.
kill -TERM "$server"
wait "$server" || true
server=

# 6.
test -s "$work/valgrind.log"
if grep -q 'batch_iter_new' "$work/valgrind.log"; then
  grep -n 'batch_iter_new' -B3 -A12 "$work/valgrind.log"
  exit 1
fi
if grep -qE 'sm_(idx|row)_scanopen' "$work/valgrind.log"; then
  grep -nE 'sm_(idx|row)_scanopen' -B3 -A12 "$work/valgrind.log"
  exit 1
fi
if grep -qE 'Invalid (read|write|free)' "$work/valgrind.log"; then
  grep -nE 'Invalid (read|write|free)' -A12 "$work/valgrind.log"
  exit 1
fi
if grep -q 'sm_tbl_open' "$work/valgrind.log"; then
  grep -n 'sm_tbl_open' -B3 -A12 "$work/valgrind.log"
  exit 1
fi

echo "leaks: PASSED"
