#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# test.sh -- build every part once, on the debug build, then run their
# tests side by side, each to a log of its own: ty, sm's levels and rel
# (sm/sm0 to sm/sm3, sm/rel), sq, aa, fx and dg. "make test" at the top runs
# it.
#
#   ./test.sh             every part
#   ./test.sh sm dg       those parts: sm is its levels and rel
#   ./test.sh sm/sm1      one level
#   ./test.sh --store col      only the Column Store's tests
#   ./test.sh --store row      all the tests but the Column Store's
#   ./test.sh --changed        the tests of what this branch changed
#
# The Column Store (sm's col and colstore, rel's test_col*, fx, dg's
# columnar tests) and the row store are tested apart: a part's tests run
# with STORE=col or STORE=row (TESTING.md). --changed reads the paths that
# differ from origin/main, with the work tree, and picks each part and its
# store from them; it says what it picked. A path it does not know
# picks everything. Before a merge, run it with no option.
#
# The tests of a part print nothing here; each part's log is
# build/test-logs/PART.log, a / of its name a -, and a line says when a
# part ends, with its time. The run fails if a part fails.
# 1. Take the lock, so that no other run goes beside this one.
# 2. Build each part, and rel, one after another: a part's tests build
#    what is stale, and two makes of one library at once would race.
# 3. Start each part's tests in the background.
# 4. As each ends, say whether it passed, and how long it took.
# 5. Fail if one failed.
cd "$(dirname "$0")" || exit 1
export DEBUG=1
sm_parts=(sm/sm0 sm/sm1 sm/sm2 sm/sm3 sm/rel)
# The parts that have Column Store tests, and the parts that have none.
col_parts=" sm/sm2 sm/sm3 sm/rel fx dg "

# store[PART] is col, row or "" for both; need[PART] is the same for the
# parts that --changed picks.
declare -A store need
mode_store=
changed=0
args=()
while [ $# -gt 0 ]; do
  case $1 in
    --store)
      # A missing value must stop here: shift 2 fails with one argument
      # left, and the loop would read the same option again.
      if [ $# -lt 2 ]; then
        echo "test.sh: --store needs a value, col or row"
        exit 1
      fi
      mode_store=$2
      shift 2
      ;;
    --changed) changed=1; shift ;;
    *) args+=("$1"); shift ;;
  esac
done
case $mode_store in
  "" | col | row) ;;
  *) echo "test.sh: --store is col or row"; exit 1 ;;
esac

# Say that PART needs the tests of STORE (col, row or both), as well as
# what it needs already.
want() {
  local cur=${need[$1]:-}
  if [ -z "$cur" ]; then
    need[$1]=$2
  elif [ "$cur" != "$2" ]; then
    need[$1]=both
  fi
}

# Pick the parts and their stores from the paths that differ from
# origin/main, and from the work tree, into need.
# 1. List the paths: the commits, the edits and the new files.
# 2. For each path, say what it needs; a path of the Column Store needs
#    col of the parts above it, a path of the row store needs row, any
#    other path of a level needs both of the parts that build on it, and
#    a path not known needs everything.
# 3. Documents need nothing.
pick_changed() {
  local base f p
  base=$(git merge-base HEAD origin/main 2> /dev/null) || base=HEAD
  while IFS= read -r f; do
    case $f in
      *.md | LICENSE* | .gitignore | .claude/* | docs/*) ;;
      fx/*)
        want fx col
        want dg col
        ;;
      sm/sm2/src/col/* | sm/sm2/test/test_annex.cc | sm/sm2/test/test_cg.cc | \
        sm/sm3/src/colstore/* | sm/sm3/test/test_colstore.cc | \
        sm/rel/test/test_col*)
        for p in sm/sm2 sm/sm3 sm/rel dg; do want $p col; done
        ;;
      dg/test/columnar* | dg/test/expected/columnar* | dg/test/colcursor.sh | \
        dg/test/fx_scan.sh | dg/test/fx_log_cancel.sh | \
        dg/src/backend/access/sm/fx_scan.c)
        want dg col
        ;;
      sm/sm0/*)
        for p in sm/sm0 sm/sm1 sm/sm2 sm/sm3 sm/rel aa fx dg; do
          want $p both
        done
        ;;
      sm/sm1/*)
        for p in sm/sm1 sm/sm2 sm/sm3 sm/rel aa dg; do want $p both; done
        ;;
      # The row store's alone: a column store table has no index. A path of
      # sm2, sm3 or rel that is in no list serves both stores.
      sm/sm2/src/tree/* | sm/sm2/src/rel/index.cc | sm/sm2/test/test_*)
        for p in sm/sm2 sm/sm3 sm/rel dg; do want $p row; done
        want aa both
        ;;
      sm/sm3/src/btree_reaper/* | sm/sm3/src/builder/* | sm/sm3/test/test_*)
        for p in sm/sm3 sm/rel dg; do want $p row; done
        want aa both
        ;;
      sm/rel/test/*) for p in sm/rel dg; do want $p row; done ;;
      sm/sm2/*) for p in sm/sm2 sm/sm3 sm/rel aa dg; do want $p both; done ;;
      sm/sm3/*) for p in sm/sm3 sm/rel aa dg; do want $p both; done ;;
      sm/rel/*) for p in sm/rel dg; do want $p both; done ;;
      ty/*)
        for p in ty sm/sm0 sm/sm1 sm/sm2 sm/sm3 sm/rel aa fx dg; do
          want $p both
        done
        ;;
      sq/*)
        want sq both
        want dg both
        ;;
      aa/*)
        want aa both
        want dg both
        ;;
      dg/test/*.sql | dg/test/expected/* | dg/test/pgregress/* | dg/test/slt/*)
        want dg row
        ;;
      dg/*) want dg both ;;
      *)
        for p in ty sm/sm0 sm/sm1 sm/sm2 sm/sm3 sm/rel sq aa fx dg; do
          want $p both
        done
        ;;
    esac
  done < <({ git diff --name-only "$base"; git ls-files -o --exclude-standard; } | sort -u)
}

parts=()
if [ $changed -eq 1 ]; then
  pick_changed
  for p in ty sm/sm0 sm/sm1 sm/sm2 sm/sm3 sm/rel sq aa fx dg; do
    [ -n "${need[$p]:-}" ] || continue
    parts+=("$p")
    [ "${need[$p]}" = both ] || store[$p]=${need[$p]}
  done
  if [ ${#parts[@]} -eq 0 ]; then
    echo "test.sh: no change that needs a test"
    exit 0
  fi
else
  for a in "${args[@]:-ty sm sq aa fx dg}"; do
    for p in $a; do
      if [ "$p" = sm ]; then
        parts+=("${sm_parts[@]}")
      else
        parts+=("$p")
      fi
    done
  done
  # --store col drops the parts with no Column Store test; --store row
  # drops fx, which tests nothing else.
  kept=()
  for p in "${parts[@]}"; do
    [ "$mode_store" = col ] && [[ $col_parts != *" $p "* ]] && continue
    [ "$mode_store" = row ] && [ "$p" = fx ] && continue
    kept+=("$p")
    store[$p]=$mode_store
  done
  parts=("${kept[@]}")
fi
logs=build/test-logs
mkdir -p "$logs"
# One run at a time: two share every build and work directory. The lock
# goes when this shell exits.
exec 9> "$logs/lock"
if ! flock -n 9; then
  echo "test.sh: another run is going (its lock is $logs/lock)"
  exit 1
fi
start=$SECONDS

# 2. Everything built first, so the tests below build nothing.
for p in ty sm sq aa fx; do
  make -C "$p" -j4 all > "$logs/build.log" 2>&1 || {
    echo "build of $p failed; see $logs/build.log"
    exit 1
  }
done
make -C sm/rel -j4 > "$logs/build.log" 2>&1 &&
  make -C dg -j4 all > "$logs/build.log" 2>&1 || {
  echo "build of rel or dg failed; see $logs/build.log"
  exit 1
}
echo "built in $((SECONDS - start)) s; testing:" \
  "$(for p in "${parts[@]}"; do echo -n "$p${store[$p]:+(${store[$p]})} "; done)"

# 3. Each part's tests, at once.
declare -A pid_part
for p in "${parts[@]}"; do
  # STORE says which store's tests the part runs; empty is both.
  make -C "$p" -j4 test STORE="${store[$p]:-}" > "$logs/${p//\//-}.log" 2>&1 &
  pid_part[$!]=$p
done

# 4. Each part as it ends.
failed=0
while [ ${#pid_part[@]} -gt 0 ]; do
  wait -n -p done_pid "${!pid_part[@]}"
  rc=$?
  p=${pid_part[$done_pid]}
  unset "pid_part[$done_pid]"
  if [ $rc -eq 0 ]; then
    echo "$p: PASSED ($((SECONDS - start)) s)"
  else
    echo "$p: FAILED ($((SECONDS - start)) s; see $logs/${p//\//-}.log)"
    failed=1
  fi
done

# 5. The run's result.
[ $failed -eq 0 ] && echo "test: PASSED (${parts[*]})"
exit $failed
