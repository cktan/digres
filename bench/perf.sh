#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# perf.sh -- keep track of digres's performance.
#
#   bench/perf.sh gate [BASE]   fail if the working tree is slower than BASE
#   bench/perf.sh full          measure the working tree against PostgreSQL
#   bench/perf.sh report        print history.tsv, by case
#
# gate builds the release server of BASE (by default the merge base with
# origin/main) and of the working tree, and runs suites/gate.cases on
# each in turn (README.md section 2). It takes about 20 minutes, and the
# builds. It appends the working tree's medians to history.tsv.
#
# full runs the same cases on PostgreSQL 18, with durable commits, and on
# the working tree. It fails no run: it records where digres stands.
#
# The exit status is 0 if nothing is slower, 1 if a case is, and 2 if
# the run failed. REPS (3), SECS (30), WARM (10), SCALE (100),
# SHARED_BUFFERS (4GB), PERF_PORT (5498) and PERF_MACHINE change the
# run; a run that is not the default's is not recorded in history.tsv.
set -euo pipefail
cd "$(dirname "$0")"
. ./lib.sh

reps=${REPS:-3} secs=${SECS:-30} warm=${WARM:-10} scale=${SCALE:-100}
work=$PWD/build/perf
machine=${PERF_MACHINE:-$(uname -m)-$(nproc)cpu}

# Print history.tsv as one block a case, the newest last.
report() {
  [ -f history.tsv ] || die "no history.tsv yet"
  awk -F'\t' 'NR > 1 { k = $3 " " $5 " " $6
      if (!(k in seen)) { order[++n] = k; seen[k] = 1 }
      out[k] = out[k] sprintf("  %s  %-10s %8s  %s\n", $1, $2, $7, $8) }
    END { for (i = 1; i <= n; i++) printf "%s\n%s", order[i], out[order[i]] }' \
    history.tsv
}

# Print the release server of commit $1, building it if it is not kept.
# It is built in a worktree of its own, with ext/ shared.
binary_of() {
  local commit=$1 bin=$work/bin/$1 tree=$work/src part
  if [ ! -x "$bin" ]; then
    mkdir -p "$work/bin"
    if [ -d "$tree" ]; then
      git -C "$tree" checkout -q --detach "$commit"
    else
      git -C "$repo" worktree add -q --detach "$tree" "$commit"
    fi
    for part in "$repo"/ext/*; do
      [ -e "$tree/ext/$(basename "$part")" ] || ln -s "$part" "$tree/ext/"
    done
    echo "perf: building $commit" >&2
    make -C "$tree/dg" release -j4 > "$work/build-base.log" 2>&1 ||
      die "the build of $commit failed: $work/build-base.log"
    cp "$tree/dg/build/digres-release" "$bin"
  fi
  echo "$bin"
}

# Run every case on side $2's server in round $1, a line each to runs.
turn() {
  local round=$1 side=$2 name clients args tps log
  start_side "$side"
  "$pgbin/pgbench" -M prepared -c 4 -j 4 -T "$warm" \
    > "$work/log/warm-$side-r$round.log" 2>&1 || die "the warm-up failed"
  while read -r name clients args; do
    case $name in '' | '#'*) continue ;; esac
    log=$work/log/$side-$name-c$clients-r$round.log
    # shellcheck disable=SC2086
    "$pgbin/pgbench" -M prepared $args -c "$clients" \
      -j $((clients < 4 ? clients : 4)) -T "$secs" > "$log" 2>&1 ||
      die "pgbench failed: $log"
    tps=$(sed -n 's/^tps = \([0-9.]*\) .*/\1/p' "$log")
    [ -n "$tps" ] || die "no tps: $log"
    grep -q '^number of failed transactions: 0 ' "$log" ||
      die "failed transactions: $log"
    echo "$round $side $name $clients $tps" >> "$work/runs"
  done < suites/gate.cases
  server_stop
  echo "perf: round $round, $side done" >&2
}

# Start the server of side $1: PostgreSQL, or a digres binary.
start_side() {
  if [ "$1" = pg ]; then
    server_start "$pgbin/postgres" "$work/data-pg" -c max_wal_size=8GB \
      -c fsync=on -c synchronous_commit=on
  else
    server_start "$work/$1" "$work/data-$1"
  fi
}

# Set commit to the working tree's, "+" if it has changes, take the lock,
# and build the working tree's release server as $work/new.
prepare() {
  commit=$(git -C "$repo" rev-parse --short=10 HEAD)
  git -C "$repo" diff --quiet HEAD -- ty sm sq aa fx dg || commit=$commit+
  mkdir -p "$work/log"
  # One run at a time: two would share the machine and the directory.
  exec 9> "$work/lock"
  flock -n 9 || die "another run is going on"
  echo "perf: building the working tree ($commit)" >&2
  make -C "$repo/dg" release -j4 > "$work/build-new.log" 2>&1 ||
    die "the build failed: $work/build-new.log"
  cp "$repo/dg/build/digres-release" "$work/new"
}

# Load each side of $@, then run every case on each, in $reps rounds.
measure() {
  local side round order
  PERF_SOCK=$(mktemp -d /tmp/perf.XXXXXX) # short path for the socket
  # Stop the server and drop the data, which is large, on any exit.
  trap 'server_stop; rm -rf "$PERF_SOCK" "$work"/data-*' EXIT
  trap 'exit 2' INT TERM
  export TMPDIR=$work
  for side in "$@"; do
    rm -f "$work/data-$side.log"
    if [ "$side" = pg ]; then
      pg_init "$work/data-pg"
    else
      check_release "$work/$side"
      server_init "$work/$side" "$work/data-$side"
    fi
    start_side "$side"
    echo "perf: loading $side, scale $scale" >&2
    "$pgbin/pgbench" -i -I dtGvp -s "$scale" > "$work/log/load-$side.log" \
      2>&1 || die "the load failed: $work/log/load-$side.log"
    server_stop
  done

  rm -f "$work/runs"
  for round in $(seq "$reps"); do
    # Who goes first alternates, so a drift favours neither.
    order="$1 $2"
    [ $((round % 2)) = 1 ] || order="$2 $1"
    for side in $order; do
      turn "$round" "$side"
    done
  done
}

# Run judge.py with $@, recording in history.tsv only a default run.
record() {
  if [ "$reps $secs $warm $scale" = "3 30 10 100" ] &&
    [ -z "${SHARED_BUFFERS:-}" ]; then
    [ -f history.tsv ] ||
      printf 'date\tcommit\tmachine\tsuite\tcase\tclients\ttps\tverdict\n' \
        > history.tsv
    ./judge.py "$@" history.tsv "$(date -u +%Y-%m-%d)" "$commit" "$machine"
  else
    ./judge.py "$@"
  fi
}

# Compare the working tree with commit $1.
gate() {
  local base commit
  base=$(git -C "$repo" rev-parse --short=10 \
    "${1:-$(git -C "$repo" merge-base HEAD origin/main)}^{commit}") ||
    die "no such commit: ${1:-the merge base with origin/main}"
  prepare
  cp "$(binary_of "$base")" "$work/base"
  measure base new
  echo "gate: $commit against $base on $machine"
  record "$work/runs" suites/gate.limits
}

# Compare the working tree with PostgreSQL.
full() {
  local commit
  prepare
  measure pg new
  echo "full: $commit against PostgreSQL on $machine"
  record --pg "$work/runs"
}

case ${1:-} in
  gate) gate "${2:-}" ;;
  full) full ;;
  report) report ;;
  *) die "usage: perf.sh gate [BASE] | full | report" ;;
esac
