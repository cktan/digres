# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# sm0.mk -- where sm's level 0 keeps its headers and its library, for a
# Makefile of a part that links sm0 alone, without the rest of sm (fx).
# Include it by its path from the including Makefile, after ty.mk:
#
#   include ../sm/sm0/sm0.mk
#
# The library is built by sm0/Makefile, which says whether it is up to
# date: DEBUG=1 builds -O1, as the other parts do. The rule is the one of
# ../../ty/ty.mk, and for the same reasons.

SM0 := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
SM0_INC := $(SM0)/include $(SM0)/../include
SM0_LIB := $(SM0)/build/libsm0.a

ifneq ($(abspath $(CURDIR)),$(SM0))
sm0_goal := $(.DEFAULT_GOAL)
.PHONY: FORCE
$(SM0_LIB): MAKEOVERRIDES :=
$(SM0_LIB): FORCE
	$(MAKE) -C $(SM0) build/libsm0.a
FORCE:
.DEFAULT_GOAL := $(sm0_goal)
endif
