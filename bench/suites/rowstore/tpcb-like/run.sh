#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# run.sh -- pgbench's built-in tpcb-like on digres and PostgreSQL 18.
#
#   make -C dg release -j4 && bench/suites/rowstore/tpcb-like/run.sh
#
# It runs ../run.sh for this script alone, with the results under
# build/run of this directory. ../run.sh lists the settings.
cd "$(dirname "$0")" || exit 1
INDEXES=pgbench WORKLOADS=tpcb-like OUT=${OUT:-$PWD/build/run} exec ../run.sh
