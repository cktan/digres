#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# run.sh -- the workloads on the one table t, on digres and PostgreSQL
# 18: the .sql files of this directory.
#
#   make -C dg release -j4 && bench/suites/rowstore/one-table/run.sh
#
# It runs ../run.sh for the groups pk and idx3 alone, with the results
# under build/run of this directory. ../run.sh lists the settings.
cd "$(dirname "$0")" || exit 1
INDEXES=${INDEXES:-pk idx3} OUT=${OUT:-$PWD/build/run} exec ../run.sh
