#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a scan a failed query leaves open leaves no memory behind
# (dg issue 35): the server runs under valgrind, and its report of the
# memory definitely lost has no read batch of an LSM index scan in it.
#
# 1. Start the server under valgrind.
# 2. Run an index scan that reads rows ahead, and make it fail, in a
#    transaction of its own, with a savepoint that rolls back, with one
#    that commits, and in a cursor fetched inside a subtransaction that
#    fails.
# 3. Stop the server, which writes valgrind's report.
# 4. Confirm the report has no batch_iter_new in it, and no invalid access.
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
SQL
[[ $(grep -c 'division by zero' "$work/psql.log") -eq 4 ]]
[[ $(grep -c ' 5050' "$work/psql.log") -ge 5 ]]

# 3.
kill -TERM "$server"
wait "$server" || true
server=

# 4.
test -s "$work/valgrind.log"
if grep -q 'batch_iter_new' "$work/valgrind.log"; then
  grep -n 'batch_iter_new' -B3 -A12 "$work/valgrind.log"
  exit 1
fi
if grep -qE 'Invalid (read|write|free)' "$work/valgrind.log"; then
  grep -nE 'Invalid (read|write|free)' -A12 "$work/valgrind.log"
  exit 1
fi

echo "leaks: PASSED ($work)"
