# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# arch.mk -- the machine digres is built for, which every Makefile that
# compiles includes by its path, and adds to every compile:
#
#   include ../arch.mk
#
# On x86-64, x86-64-v3: AVX2, FMA, BMI2, which every Xeon since 2020
# and every EPYC since Zen 2 has (BUILDING.md). It is pinned, so that
# the compiler's default and the build machine change nothing: a build
# on an older distribution still uses AVX2, and one on a newer machine
# uses nothing past it. Another machine keeps the compiler's default.
ARCH_FLAGS := $(if $(filter x86_64,$(shell uname -m)),-march=x86-64-v3)
