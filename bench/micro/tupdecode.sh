#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# tupdecode.sh -- time the decode of a row alone, with no scan: 100,000
# tuples of 100 columns, end to end in memory, by sm2's codec and by
# PostgreSQL 18's own deform code. ../../sm/TUPLE_PLAN.md has the reasons.
#
#   bench/micro/tupdecode.sh [dg|pg]
#
# With no argument, both. Each line: the server, the table (int: 100 int4;
# null: 49 of them null; text: 10 of them text; mixed: int4, int8, text,
# bool and int8 in turn), the column n, "first" for the first n columns or
# "alone" for column n alone, ns a row, bytes a row, and a sum, the same on
# both. It is a time, not a count of instructions: run it on an idle
# machine, more than once. Set CPU to the processor to run on (default 2). sm's release library
# is built if it is stale.
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD
cpu=${CPU:-2}
what=${1:-all}
mkdir -p bench/build
work=$root/$(mktemp -d bench/build/tupdecode.XXXXXX)
sock=$(mktemp -d /tmp/tupdecode.XXXXXX)
trap '
  if [ -n "${server:-}" ]; then
    kill -INT "$server" 2>/dev/null || true
    wait "$server" 2>/dev/null || true
  fi
  rm -rf "$work" "$sock"
' EXIT

# digres: a program on sm's release library.
if [ "$what" != pg ]; then
  {
    make -C ty -j4 build/libty-release.a
    make -C sm -j4 BUILD=build/release OPTFLAGS="-O3 -DNDEBUG" \
      build/release/libsm.a
  } > "$work/build.log" 2>&1 || { tail -20 "$work/build.log" >&2; exit 1; }
  g++ -O3 -DNDEBUG -std=c++20 -fno-rtti -Wall -Wextra \
    -Ism/sm2/include -Ism/sm1/include -Ism/sm0/include -Ism/include \
    -Ity/include bench/micro/tupdecode/tupdecode.cc -o "$work/tupdecode" \
    sm/build/release/libsm.a ty/build/libty-release.a \
    "$(find ext/rocksdb-11.13.2 -name librocksdb.a ! -path '*tsan*' | head -1)" \
    -licui18n -licuuc -licudata -llz4 -lz -lssl -lcrypto -lpthread -ldl -lm
  taskset -c "$cpu" "$work/tupdecode"
fi

# PostgreSQL: a function of an extension, in a server of its own.
if [ "$what" != dg ]; then
  pgbin=${PGBIN:-$root/ext/pg18.6/install/bin}
  gcc -O2 -fPIC -shared -fno-strict-aliasing -fwrapv \
    -I"$("$pgbin/pg_config" --includedir-server)" \
    bench/micro/tupdecode/tupdecode_pg.c -o "$work/tupdecode_pg.so"
  "$pgbin/initdb" -A trust -D "$work/data" > "$work/initdb.log" 2>&1
  taskset -c "$cpu" "$pgbin/postgres" -D "$work/data" -k "$sock" \
    -c listen_addresses= > "$work/server.log" 2>&1 &
  server=$!
  for _ in $(seq 100); do
    grep -q "ready to accept connections" "$work/server.log" && break
    sleep 0.1
  done
  {
    echo "create function tupdecode(text, int) returns text language c" \
      "as '$work/tupdecode_pg.so';"
    for table in int null text mixed; do
      for n in 1 10 50 100; do
        echo "select tupdecode('$table', $n);"
      done
    done
  } | "$pgbin/psql" -X -qAt -v ON_ERROR_STOP=1 -h "$sock" -d postgres
fi
