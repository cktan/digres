#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# Verify that the gate's judge fails a slowdown, passes noise, and
# refuses a run that is not whole.
#
# 1. Judge two rounds where new is 2% under base: it passes.
# 2. Judge two rounds where new is 20% under base: it fails, status 1.
# 3. Judge the same with a limit of 30% for the case: it passes.
# 4. Judge rounds where the machine halves in speed between them: the
#    ratio within a round hides it, and it passes.
# 5. Judge a round that lacks a side, and an empty file: status 2.
# 6. Judge with a history file: one line a case is appended to it.
# 7. Compare with PostgreSQL: it passes at half its speed, records
#    both, and refuses a round that lacks a side.
set -u
cd "$(dirname "$0")/.."
work=$(mktemp -d build/judge.XXXXXX 2> /dev/null) ||
  { mkdir -p build && work=$(mktemp -d build/judge.XXXXXX); }
trap 'rm -rf "$work"' EXIT
failed=0
: > "$work/limits"

# Judge the runs on standard input; fail unless the status is $1.
expect() {
  local want=$1 got
  shift
  cat > "$work/runs"
  ./judge.py "$work/runs" "$work/limits" "$@" > "$work/out" 2>&1
  got=$?
  [ "$got" = "$want" ] ||
    { echo "judge: FAILED: status $got, not $want"; cat "$work/out"; failed=1; }
}

expect 0 <<< $'1 base tpcb 1 100\n1 new tpcb 1 98\n2 new tpcb 1 98\n2 base tpcb 1 100'
slow=$'1 base tpcb 1 100\n1 new tpcb 1 80\n2 new tpcb 1 80\n2 base tpcb 1 100'
expect 1 <<< "$slow"
echo 'tpcb 1 0.30' > "$work/limits"
expect 0 <<< "$slow"
: > "$work/limits"
expect 0 <<< $'1 base tpcb 1 100\n1 new tpcb 1 99\n2 new tpcb 1 50\n2 base tpcb 1 50\n3 base tpcb 1 50\n3 new tpcb 1 50'
expect 2 <<< '1 base tpcb 1 100'
expect 2 < /dev/null
expect 1 "$work/history" 2026-01-01 abc m <<< "$slow"
[ "$(cat "$work/history")" = $'2026-01-01\tabc\tm\tgate\ttpcb\t1\t80\tslower' ] ||
  { echo "judge: FAILED: the history line"; cat "$work/history"; failed=1; }
# Compare the runs on standard input with PostgreSQL's; fail unless the
# status is $1.
expect_pg() {
  local want=$1 got
  shift
  cat > "$work/runs"
  ./judge.py --pg "$work/runs" "$@" > "$work/out" 2>&1
  got=$?
  [ "$got" = "$want" ] ||
    { echo "judge: FAILED: --pg status $got, not $want"; cat "$work/out"; failed=1; }
}
expect_pg 0 "$work/full" 2026-01-01 abc m <<< $'1 pg tpcb 1 100\n1 new tpcb 1 50'
[ "$(cat "$work/full")" = $'2026-01-01\tabc\tm\tfull\ttpcb\t1\t50\t50% of pg\n2026-01-01\tabc\tm\tfull-pg\ttpcb\t1\t100\t-' ] ||
  { echo "judge: FAILED: the full history lines"; cat "$work/full"; failed=1; }
expect_pg 2 <<< '1 pg tpcb 1 100'
[ "$failed" = 0 ] && echo "judge: PASSED"
exit "$failed"
