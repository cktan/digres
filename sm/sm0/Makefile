# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# sm0 -- level 0 of the stack: the error state, the log hook,
# the general-purpose helpers every level above uses, and the
# system services sm and dg build on (sm_sys.h).
#
#   make -j4          libsm0.a, and the test binary
#   make test         build, then run the tests, and again as make asan
#   make tsan         the tests under the thread sanitizer
#   make asan         the tests under the address and UB sanitizers
#   make format       clang-format include/, src/ and test/ in place
#   make clean        remove build/
#
# Setting DEBUG=1 in the environment builds -O1 -g instead of
# -O3 -DNDEBUG:
#
#   DEBUG=1 make -j4
#
# The flags are recorded in build/flags, so changing DEBUG (or
# CXX, or CXXFLAGS) rebuilds everything rather than linking
# objects compiled with the old ones.

# DEBUG=1: no optimization, the symbols, and assert(); otherwise -O3
# with NDEBUG, so assert() is compiled out.
ifeq ($(DEBUG),1)
OPTFLAGS := -O1 -g
else
OPTFLAGS := -O3 -DNDEBUG
endif

CXX      ?= g++
CXXFLAGS ?= $(OPTFLAGS)
# The machine built for: ARCH_FLAGS (../../arch.mk).
include ../../arch.mk
CXXFLAGS += $(ARCH_FLAGS) -std=c++20 -fno-rtti -Wall -Wextra -Iinclude -I../include -Isrc \
            -MMD -MP
# doctest, for the tests (../../ext/doctest).
CXXFLAGS += -I../../ext/doctest
LDLIBS   += -lpthread

BUILD := build

# The compiler and flags every object is built with. Rewriting
# the file when they change makes it newer than the objects, so
# each one is rebuilt below.
FLAGS      := $(CXX) $(CXXFLAGS) $(LDLIBS)
FLAGS_FILE := $(BUILD)/flags
$(shell mkdir -p $(BUILD); \
        [ "$$(cat $(FLAGS_FILE) 2>/dev/null)" = '$(FLAGS)' ] || \
        echo '$(FLAGS)' > $(FLAGS_FILE))

LIB_SRCS  := $(wildcard src/*.cc)
LIB_OBJS  := $(LIB_SRCS:src/%.cc=$(BUILD)/src/%.o)
TEST_SRCS := $(wildcard test/*.cc)
TEST_OBJS := $(TEST_SRCS:test/%.cc=$(BUILD)/test/%.o)

LIB      := $(BUILD)/libsm0.a
TEST_BIN := $(BUILD)/test_sm0

FORMAT_FILES := $(wildcard src/*.cc test/*.cc include/sm0*.h include/sm_*.h)

.PHONY: all test tsan asan format clean

all: $(LIB) $(TEST_BIN)

# Rebuilt from scratch, so an object whose source is gone leaves it.
$(LIB): $(LIB_OBJS)
	rm -f $@
	$(AR) rcs $@ $^

$(TEST_BIN): $(TEST_OBJS) $(LIB)
	$(CXX) $(CXXFLAGS) -o $@ $(TEST_OBJS) $(LIB) $(LDLIBS)

# The flags it is built with, which build_flags() reports.
$(BUILD)/src/error.o: CXXFLAGS += -D'SM0_BUILD_FLAGS="$(strip $(OPTFLAGS) $(ARCH_FLAGS))"'

$(BUILD)/src/%.o: src/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILD)/test/%.o: test/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# The plain build's tests run under the sanitizers too, so that asan does
# not break unseen; a build of another place, as asan's own, runs once.
test: all
	$(RUN) $(TEST_BIN) -E
ifeq ($(BUILD),build)
	$(MAKE) asan
endif

# The tests again, built apart under a sanitizer. The thread
# sanitizer cannot run with the address space randomised, hence
# setarch -R.
tsan:
	$(MAKE) BUILD=$(BUILD)/tsan OPTFLAGS="-O1 -g -fsanitize=thread" \
	    RUN="setarch $$(uname -m) -R" test

# The UB sanitizer only prints what it finds, unless told to stop.
asan:
	$(MAKE) BUILD=$(BUILD)/asan \
	    OPTFLAGS="-O1 -g -fsanitize=address,undefined" \
	    RUN="env UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1" test

format:
	clang-format -i $(FORMAT_FILES)

clean:
	rm -rf $(BUILD)

-include $(LIB_OBJS:.o=.d) $(TEST_OBJS:.o=.d)
