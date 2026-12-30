#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# asan.sh -- run a doctest binary built under the address and UB sanitizers,
# in parts side by side, as one process would take minutes (make asan).
#
#   asan.sh TEST_BIN
#
# ASAN_JOBS parts run at once, 4 if it is not set. A test makes its own
# home directory, so the parts see nothing of each other.
# 1. Ask the binary for the number of its cases, and cut them into parts.
# 2. Run each part. It fails for a failed case, a memory error, a leak, or
#    undefined behavior, which the UB sanitizer alone would only print. One
#    that ends without doctest's last line has not run each of its cases.
# 3. Print the output of each part that failed, and fail if one did.
set -o pipefail
bin=$1
parts=24
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
# 1.
total=$("$bin" --count | sed -n 's/.*filters: *\([0-9][0-9]*\).*/\1/p')
[ -n "$total" ] || { echo "$bin: no count of its test cases"; exit 1; }
logs=$(mktemp -d "${TMPDIR:-/tmp}/sm_asan.XXXXXX") || exit 1
trap 'rm -rf "$logs"' EXIT
# 2.
export bin logs
for i in $(seq 0 $((parts - 1))); do
  first=$((i * total / parts + 1)) last=$(((i + 1) * total / parts))
  [ $first -gt $last ] || echo "$first $last"
done | xargs -P "${ASAN_JOBS:-4}" -L1 bash -c '
  "$bin" -E --first="$0" --last="$1" > "$logs/$0" 2>&1 &&
    grep -q "Status: SUCCESS" "$logs/$0" ||
    mv "$logs/$0" "$logs/$0.failed"'
# 3.
for f in "$logs"/*.failed; do
  [ -e "$f" ] || continue
  cat "$f"
  bad=1
done
[ -z "$bad" ] || { echo "$bin: FAILED under the sanitizers"; exit 1; }
echo "$bin: $total cases pass under the sanitizers"
