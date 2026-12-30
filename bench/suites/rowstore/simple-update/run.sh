#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# run.sh -- pgbench's built-in simple-update on digres and PostgreSQL 18.
#
#   make -C dg release -j4 && bench/suites/rowstore/simple-update/run.sh
#
# It runs ../run.sh for this script alone, with the results under
# build/run of this directory. ../run.sh lists the settings.
cd "$(dirname "$0")" || exit 1
INDEXES=pgbench WORKLOADS=simple-update OUT=${OUT:-$PWD/build/run} exec ../run.sh
