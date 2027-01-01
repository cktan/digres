#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that a cancel or a timeout which comes while fx logs a spill file it
# deleted still ends the statement (../../ISSUE.md dg issue 145).
# 1. Start a server whose log goes to a pipe, and load 2,400,000 groups.
# 2. Make the pipe's reader slow: a spill then spends most of its time in the
#    log's writes, and an interrupt nearly always comes in one.
# 3. Three times, run an aggregate that spills, wait until the log shows 20
#    more files, and cancel it: it fails with the cancel's error.
# 4. Run it with a statement_timeout: it fails with the timeout's error.
# 5. Confirm no temporary file is left.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
digres=${DIGRES:-$root/dg/build/digres}
psql=$root/ext/pg18.6/install/bin/psql
mkdir -p "$root/bench/build/fx-log-cancel"
work=$(mktemp -d "$root/bench/build/fx-log-cancel/test.XXXXXX")
socket=$(mktemp -d /tmp/fx-log-cancel.XXXXXX)
export TMPDIR=$work PGHOST=$socket PGDATABASE=postgres
server=
# End the server, and its log's reader with it; keep a failed run's directory.
cleanup() {
  local status=$?
  rm -f "$work/slow"
  if [[ -n $server ]]; then
    kill -TERM "$server" 2> /dev/null || true
    wait "$server" || true
  fi
  rmdir "$socket"
  if (( status == 0 )); then
    rm -rf "$work"
  else
    echo "fx_log_cancel: kept $work"
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
fail() { echo "fx_log_cancel: $*"; exit 1; }

# 1. The server, and the reader of its log: fast until the file "slow" is
#    there, then 30 ms for each 400 bytes, from a pipe of one page.
"$digres" --init "$work/data" > "$work/init.log" 2>&1
mkfifo "$work/pipe"
python3 - "$work" <<'PY' &
import fcntl, os, sys, time
work = sys.argv[1]
pipe = os.open(work + "/pipe", os.O_RDONLY)
fcntl.fcntl(pipe, 1031, 4096)  # F_SETPIPE_SZ
with open(work + "/server.log", "wb", 0) as log:
    while data := os.read(pipe, 400):
        log.write(data)
        if os.path.exists(work + "/slow"):
            time.sleep(0.03)
PY
"$digres" -D "$work/data" -k "$socket" -h '' > "$work/pipe" 2>&1 &
server=$!
for _ in $(seq 300); do
  grep -qs 'ready to accept connections' "$work/server.log" && break
  kill -0 "$server" 2> /dev/null || break
  sleep 0.1
done
grep -q 'ready to accept connections' "$work/server.log" || fail "no server"
q() { "$psql" -XAtq -v ON_ERROR_STOP=1 "$@"; }
q -c "CREATE TABLE fx_spill (x int) WITH (storage = columnar)" \
  -c "INSERT INTO fx_spill SELECT generate_series(1, 2400000)"
agg='SELECT x, count(*), count(x), sum(x), min(x), max(x) FROM fx_spill GROUP BY x'
files() { grep -c 'temporary file: path .*pgsql_tmp-' "$work/server.log" || true; }

# 2. The log is slow from here.
touch "$work/slow"

# 3. A cancel, while fx deletes its files. The log's line of a file names the
#    session: "[pid] LOG:  temporary file: ...".
for round in 1 2 3; do
  before=$(files)
  q -c "SET log_temp_files = 0; $agg" > /dev/null 2> "$work/cancel.$round" &
  query=$!
  while (( $(files) < before + 20 )); do
    kill -0 "$query" 2> /dev/null || fail "round $round: ended before the cancel"
    sleep 0.05
  done
  pid=$(sed -n 's/.*\[\([0-9]*\)\] LOG:  temporary file: .*/\1/p' \
    "$work/server.log" | tail -n 1)
  [[ $(q -c "SELECT pg_cancel_backend($pid)") == t ]] ||
    fail "round $round: no cancel was sent"
  if wait "$query"; then fail "round $round: the cancel was lost"; fi
  grep -q 'canceling statement due to user request' "$work/cancel.$round" ||
    fail "round $round: $(cat "$work/cancel.$round")"
done

# 4. A timeout.
if q -c "SET statement_timeout = '2s'; SET log_temp_files = 0; $agg" \
  > /dev/null 2> "$work/timeout"; then
  fail "the timeout was lost"
fi
grep -q 'canceling statement due to statement timeout' "$work/timeout" ||
  fail "the timeout: $(cat "$work/timeout")"

# 5. Nothing is left.
[[ $(find "$work/data" -name 'pgsql_tmp-*' -type f | wc -l) -eq 0 ]] ||
  fail "a temporary file is left"
echo "fx_log_cancel: PASSED"
