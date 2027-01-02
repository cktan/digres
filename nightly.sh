#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# nightly.sh -- run the tests that "make test" is too short for: whole
# suites under the sanitizers, the tests on the release build, and the long
# scripts of dg and sq (TEST_REVIEW.md section 6). It takes about 2
# hours, 10 GB of disk and every core: run it at night, on a machine with no
# other work.
#
#   ./nightly.sh                    every job, on the newest origin/main
#   ./nightly.sh JOB...             those jobs; --list names them
#   ./nightly.sh --commit REF ...   on another commit
#
# It never builds in the checkout it is started from. Everything is in
# NIGHTLY_DIR, bench/build/nightly if that is not set:
#   src/              a git worktree of its own, at the commit tested
#   runs/TIME/        one run: summary, JOB.log, and JOB.data, the test
#                     directories a failed job left; kept for 7 days
#   latest            a link to the newest run
#
# 1. Take the lock, so that no other run goes beside this one.
# 2. Fetch origin, and check the commit out in src/.
# 3. Go on as the nightly.sh of that commit, whose jobs fit its tests.
# 4. Run each job, one after another, each with a time limit and a log. A
#    job that fails does not stop the others.
# 5. Write each job's result and time to the summary, and for one that
#    failed the command that runs it again.
# 6. Fail if one failed.

# Each job: its name, its limit in minutes, and its command, which runs at
# the top of src/ and stops at the first part of it that fails.
jobs=()
declare -A limit command
job() {
  jobs+=("$1")
  limit[$1]=$2
  command[$1]=$3
}
# The tests of every check-in come first: if they fail, read them first.
job test 30 'make -j4 test'
# The thread sanitizer. "make tsan" of sm1, sm2 and sm3 runs a few cases;
# here all of them run. The case of sm3 left out does not end: its writers
# grow the table that its scans read (TEST_REVIEW.md section 3.3).
job tsan-ty 20 'make -C ty -j4 tsan'
job tsan-sq 20 'make -C sq -j4 tsan'
job tsan-sm0 20 'make -C sm/sm0 -j4 tsan'
job tsan-sm1 45 'make -C sm/sm1 -j4 tsan TSAN_TESTS="*"'
job tsan-sm2 45 'make -C sm/sm2 -j4 tsan
  setarch $(uname -m) -R sm/sm2/build/tsan/test_sm2 -E'
job tsan-sm3 60 'make -C sm/sm3 -j4 tsan
  setarch $(uname -m) -R sm/sm3/build/tsan/test_sm3 -E \
    -tce="tree: scans agree with the rows under writers moving them"'
job tsan-aa 30 'make -C aa -j4 tsan'
job tsan-fx 30 'make -C fx -j4 tsan'
job tsan-dg 60 'make -C dg -j4 all
  make -j4 tsan'
# The address and undefined behavior sanitizers.
job asan-sm 45 'make -C sm -j4 asan'
job asan-aa 30 'make -C aa -j4 asan'
job asan-fx 30 'make -C fx -j4 asan'
# The tests on the optimized build, without assertions. Its chunks hold
# more values than a debug build's (ty/include/ty_chunk.h): ty.mk builds
# ty's library as DEBUG says, so it is unset here. pgregress, initdb and
# colcursor name the debug server themselves, and fx_scan counts on a debug
# build's small row groups, so they are not here.
job release-units 45 'unset DEBUG
  rc=0
  for d in ty sm/sm0 sm/sm1 sm/sm2 sm/sm3 aa fx; do
    make -C $d -j4 BUILD=build/release test || rc=1
  done
  exit $rc'
job release-dg 45 'make -C dg -j4 all build/numbin build/slt
  make -C dg -j4 release
  export DIGRES=$PWD/dg/build/digres-release
  export PATH=$PWD/ext/pg18.6/install/bin:$PATH
  rc=0
  for t in run server fx_decimal estimate_drift slt; do
    dg/test/$t.sh || rc=1
  done
  exit $rc'
# What is too long for "make test".
job isolation 30 'make -C dg -j4 isolation'
job slt 30 'make -C dg -j4 slt'
job slt-corpus 60 'make -C dg -j4 slt-corpus'
job sq-corpus 20 'make -C sq -j4 corpus-test'
job leaks 30 'make -C dg -j4 leaks'
# Random queries, each night from another seed: on PostgreSQL 18, and on a
# row store and a column store table of digres.
job sqldiff 30 'make -C dg -j4 all
  dg/test/sqldiff.py --count 20000'

cd "$(dirname "$0")" || exit 2
ref=
picked=()
while [ $# -gt 0 ]; do
  case $1 in
    --list) printf '%s\n' "${jobs[@]}"; exit 0 ;;
    --commit)
      [ $# -ge 2 ] || { echo "nightly: --commit needs a value"; exit 2; }
      ref=$2
      shift
      ;;
    -*) echo "nightly: no option $1"; exit 2 ;;
    *) picked+=("$1") ;;
  esac
  shift
done

if [ -z "$NIGHTLY_RUN" ]; then
  dir=${NIGHTLY_DIR:-$PWD/bench/build/nightly}
  mkdir -p "$dir/runs" || exit 2
  # 1. The lock goes when this shell, which step 3 replaces, exits.
  exec 9> "$dir/lock"
  flock -n 9 || { echo "nightly: another run is going ($dir/lock)"; exit 2; }
  # 2.
  if [ -z "$ref" ]; then
    git fetch -q origin || { echo "nightly: cannot fetch origin"; exit 2; }
    ref=origin/main
  fi
  commit=$(git rev-parse --verify -q "$ref^{commit}") ||
    { echo "nightly: no commit $ref"; exit 2; }
  src=$dir/src
  if [ -e "$src/.git" ]; then
    git -C "$src" checkout -q --force --detach "$commit" || exit 2
  else
    git worktree add -q -f --detach "$src" "$commit" || exit 2
  fi
  # PostgreSQL and RocksDB, as this checkout built them; src/ builds what
  # is not there.
  for f in ext/dl ext/pg18.6 ext/rocksdb-*[0-9]; do
    [ -e "$f" ] && [ ! -e "$src/$f" ] && ln -s "$(realpath "$f")" "$src/$f"
  done
  # 3.
  run=$dir/runs/$(date +%Y-%m-%d-%H%M%S)
  mkdir "$run" && ln -sfn "$run" "$dir/latest" || exit 2
  [ -x "$src/nightly.sh" ] || { echo "nightly: $ref has no nightly.sh"; exit 2; }
  NIGHTLY_RUN=$run exec "$src/nightly.sh" "${picked[@]}"
fi

run=$NIGHTLY_RUN
unset NIGHTLY_RUN
for j in "${picked[@]}"; do
  [ -n "${command[$j]}" ] || { echo "nightly: no job $j (see --list)"; exit 2; }
done
find "$run/.." -mindepth 1 -maxdepth 1 -type d -name '20*' -mtime +7 \
  -exec rm -rf {} +

# A run of every job builds from nothing, as a build made over an old one
# can hide a fault. The corpus stays: it is a download.
if [ ${#picked[@]} -eq 0 ]; then
  picked=("${jobs[@]}")
  git clean -xfdq -e /ext/ -e /dg/build/slt-corpus/
  # A full disk fails tests in ways that look like faults.
  if [ "$(df --output=avail -BG . | tail -n 1 | tr -dc 0-9)" -lt 10 ]; then
    echo "nightly: less than 10 GB is free in $PWD" | tee "$run/summary"
    exit 2
  fi
fi

# RocksDB's own race (ISSUE.md, RocksDB issue 1), which is harmless.
echo 'race:rocksdb::crc32c::IsFastCrc32Supported' > "$run/tsan.supp"
export DEBUG=1 TSAN_OPTIONS="suppressions=$run/tsan.supp"
commit=$(git rev-parse HEAD)
say() { echo "$*" | tee -a "$run/summary"; }
say "nightly: $(git log -1 --format='%h %s')"
say "$(date '+%F %T'), $(uname -nm), $(nproc) cores; logs in $run"

# Run the job in a process group of its own, which timeout stops whole.
# What it leaves is moved into the run's directory if it fails.
run_job() {
  local name=$1 log=$run/$1.log start=$SECONDS status result d seed
  export TMPDIR=$run/$name.data/tmp
  mkdir -p "$TMPDIR"
  # What the job before left, so that a failure keeps its own data alone.
  rm -rf dg/build/test bench/build
  timeout -k 60 "${limit[$name]}m" bash -ec "${command[$name]}" \
    > "$log" 2>&1 < /dev/null 9>&- &
  job_pid=$!
  wait $job_pid
  status=$?
  if [ $status -eq 124 ] || [ $status -eq 137 ]; then
    result="TIMED OUT"
  elif [ $status -ne 0 ]; then
    result=FAILED
  elif grep -qE '^[a-z_]+: SKIPPED \(' "$log"; then
    # A script whose tools are not there says so, and exits 0.
    result=SKIPPED
  else
    result=PASSED
  fi
  say "$(printf '%-14s %-9s %5d s' "$name" "$result" $((SECONDS - start)))"
  # The seed of a job that has one, without which a failure is not repeated.
  seed=$(grep -m 1 -oE '^[a-z_]+: seed [^ ,]+' "$log") && say "  $seed"
  if [ "$result" = PASSED ]; then
    rm -rf "$run/$name.data"
    return 0
  fi
  for d in dg/build/test bench/build; do
    [ -d "$d" ] && mv "$d" "$run/$name.data/${d//\//-}"
  done
  say "  log: $log"
  say "  again: ./nightly.sh --commit $commit $name"
  return 1
}

# A run that is stopped stops its job too.
trap 'kill "$job_pid" 2> /dev/null; say "nightly: STOPPED"; exit 2' INT TERM

# What the jobs share. On an ARM CPU a program under the thread
# sanitizer needs the preload of dg/test/nobti.cc; elsewhere that does
# nothing.
make -C dg build/nobti.so > "$run/prepare.log" 2>&1 ||
  { say "nightly: FAILED (nobti.so does not build; see $run/prepare.log)"; exit 1; }

# 4. and 5.
failed=()
for j in "${picked[@]}"; do
  [[ $j != tsan-* ]] ||
    command[$j]="export LD_PRELOAD=$PWD/dg/build/nobti.so
${command[$j]}"
  run_job "$j" || failed+=("$j")
done

# 6.
if [ ${#failed[@]} -eq 0 ]; then
  say "nightly: PASSED (${#picked[@]} jobs, $((SECONDS / 60)) min)"
else
  say "nightly: FAILED (${failed[*]}; $((SECONDS / 60)) min)"
  exit 1
fi
