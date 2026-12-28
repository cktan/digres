# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# lib.sh -- what the benchmark scripts share: PostgreSQL's tools, and a
# digres server of the script's own. Source it; do not run it.
#
# The caller sets PERF_SOCK (a directory for the socket) and calls
# server_stop on exit.

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
pgbin=${PGBIN:-$repo/ext/pg18.6/install/bin}
export PGPORT=${PERF_PORT:-5498} PGPASSWORD=pw PGDATABASE=postgres
server_pid=

# Print a message and exit with status 2: the run itself failed.
die() {
  echo "perf: $*" >&2
  exit 2
}

# Refuse binary $1 unless every part of it is a release build.
check_release() {
  local built
  built=$("$1" --build) || die "$1 does not run"
  grep -q -- -DNDEBUG <<< "$built" && ! grep -q -- ' -O1' <<< "$built" ||
    die "$1 is not a release build"
}

# Make a data directory $2 with binary $1.
server_init() {
  rm -rf "$2"
  echo pw > "$2.pw"
  "$1" --init --pwfile="$2.pw" "$2" > "$2.init.log" 2>&1 ||
    die "initdb failed: $2.init.log"
}

# Make a PostgreSQL data directory $1.
pg_init() {
  rm -rf "$1"
  "$pgbin/initdb" -D "$1" > "$1.init.log" 2>&1 ||
    die "initdb failed: $1.init.log"
}

# Start binary $1 on data directory $2, and wait until it accepts; more
# arguments go to the server.
server_start() {
  local bin=$1 data=$2
  shift 2
  export PGHOST=$PERF_SOCK
  "$bin" -D "$data" -k "$PERF_SOCK" -p "$PGPORT" -c listen_addresses= \
    -c shared_buffers="${SHARED_BUFFERS:-4GB}" -c max_connections=100 "$@" \
    >> "$data.log" 2>&1 &
  server_pid=$!
  local i
  for i in $(seq 240); do
    "$pgbin/pg_isready" -q && return 0
    kill -0 "$server_pid" 2> /dev/null || break
    sleep 0.5
  done
  die "the server did not start: $data.log"
}

# Stop the server this script started, if one runs.
server_stop() {
  [ -n "$server_pid" ] || return 0
  # A fast shutdown: it ends the sessions and waits for none.
  kill -INT "$server_pid" 2> /dev/null || true
  wait "$server_pid" || echo "perf: the server ended with status $?" >&2
  server_pid=
}
