# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# sm2 -- build the type and tuple library and its tests.
#
#   make -j4          libsm2.a and the test binary
#   make test         build, then run the tests
#   make tsan         the B+tree's tests under the thread sanitizer
#   make asan         the tests under the address and UB sanitizers
#   make format       clang-format src/ and test/ in place
#   make clean        remove build/
#
# sm2 builds against sm1's headers and links sm1's library: sm1's
# error state reports sm2's failures too (../ROWSTORE.md §8). The
# library is built through sm1's own Makefile when it is missing
# or out of date.
#
# Setting DEBUG=1 in the environment builds -O1 -g instead of
# -O3 -DNDEBUG,
# and the flags are recorded in build/flags, as in sm1.
#
# include/sm2.h is aligned by hand and is not formatted, nor is
# src/ryu/, PostgreSQL's float printers copied verbatim and built
# as C (src/ryu/postgres_fe.h).

# DEBUG=1: no optimization, the symbols, and assert(); otherwise -O3
# with NDEBUG, so assert() is compiled out.
ifeq ($(DEBUG),1)
OPTFLAGS := -O1 -g
else
OPTFLAGS := -O3 -DNDEBUG
endif

SM0 := ../sm0
SM1 := ../sm1

CC       ?= gcc
CFLAGS   ?= $(OPTFLAGS)
# The machine built for: ARCH_FLAGS (../../arch.mk).
include ../../arch.mk
CFLAGS   += $(ARCH_FLAGS) -std=c11 -Wall -DFRONTEND -Isrc/ryu -MMD -MP
CXX      ?= g++
CXXFLAGS ?= $(OPTFLAGS)
CXXFLAGS += $(ARCH_FLAGS) -std=c++20 -fno-rtti -Wall -Wextra -Iinclude -Isrc/type -Isrc/ryu \
            -I$(SM1)/include -I$(SM0)/include -I../include \
            -MMD -MP
# RocksDB, built in ../../ext: the release build's, or with make tsan
# the instrumented one.
include ../../ext/ext.mk
CXXFLAGS += -I$(DOCTEST_INC)
# ty, which sm1's threads call; this level's tests link it, and its flag
# bytes are a CG's.
include ../../ty/ty.mk
CXXFLAGS += -I$(TY_INC)
ROCKSDB_LIB ?= $(ROCKSDB_REL)
LDLIBS   += $(ROCKSDB_LIB) $(ROCKSDB_DEPS) -licui18n -licuuc -licudata \
            $(TY_LIB) -lpthread

BUILD := build

# The compiler and flags every object is built with. Rewriting
# the file when they change makes it newer than the objects, so
# each one is rebuilt below.
FLAGS      := $(CC) $(CFLAGS) $(CXX) $(CXXFLAGS) $(LDLIBS)
FLAGS_FILE := $(BUILD)/flags
$(shell mkdir -p $(BUILD); \
        [ "$$(cat $(FLAGS_FILE) 2>/dev/null)" = '$(FLAGS)' ] || \
        echo '$(FLAGS)' > $(FLAGS_FILE))

LIB_SRCS  := $(wildcard src/*/*.cc)
LIB_OBJS  := $(LIB_SRCS:src/%.cc=$(BUILD)/src/%.o)
RYU_SRCS  := $(wildcard src/ryu/*.c)
LIB_OBJS  += $(RYU_SRCS:src/%.c=$(BUILD)/src/%.o)
TEST_SRCS := $(wildcard test/*.cc)
TEST_OBJS := $(TEST_SRCS:test/%.cc=$(BUILD)/test/%.o)

LIB      := $(BUILD)/libsm2.a
SM0_LIB  := $(SM0)/$(BUILD)/libsm0.a
SM1_LIB  := $(SM1)/$(BUILD)/libsm1.a
TEST_BIN := $(BUILD)/test_sm2

# Everything but the generated fixture header and src/ryu/.
FORMAT_FILES := $(filter-out test/pg_fixtures.h src/ryu/%, \
    $(wildcard src/*/*.cc src/*/*.h test/*.cc test/*.h))

.PHONY: all test tsan asan format clean FORCE

all: $(LIB) $(TEST_BIN)

# A target that is never up to date, for the libraries of other parts.
FORCE:

# Rebuilt from scratch, so an object whose source is gone leaves it.
$(LIB): $(LIB_OBJS)
	rm -f $@
	$(AR) rcs $@ $^

# The lower levels' makes run every time (FORCE); make reads each
# library's time again after, so what links it is relinked only if it is
# newer (../../ty/ty.mk).
# sm0's Makefile decides whether its library is up to date.
$(SM0_LIB): FORCE
	$(MAKE) -C $(SM0) BUILD=$(BUILD) OPTFLAGS='$(OPTFLAGS)' $(BUILD)/libsm0.a

# sm1's Makefile decides whether its library is up to date.
$(SM1_LIB): FORCE
	$(MAKE) -C $(SM1) BUILD=$(BUILD) OPTFLAGS='$(OPTFLAGS)' $(BUILD)/libsm1.a

$(TEST_BIN): $(TEST_OBJS) $(LIB) $(SM1_LIB) $(SM0_LIB) $(ROCKSDB_LIB) \
    $(TY_LIB)
	$(CXX) $(CXXFLAGS) -o $@ $(TEST_OBJS) $(LIB) $(SM1_LIB) $(SM0_LIB) \
	    $(LDLIBS)

# The flags it is built with, which build_flags() reports.
$(BUILD)/src/tuple/tuple.o: CXXFLAGS += -D'SM2_BUILD_FLAGS="$(strip $(OPTFLAGS) $(ARCH_FLAGS))"'

$(BUILD)/src/%.o: src/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILD)/src/%.o: src/%.c $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/test/%.o: test/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# STORE=col runs only the Column Store's test files, STORE=row all the
# others, and neither all of them (../../TESTING.md).
COL_TEST_FILES := *test_annex.cc,*test_cg.cc
STORE_ARGS := $(if $(filter col,$(STORE)),-sf="$(COL_TEST_FILES)")$(if $(filter row,$(STORE)),-sfe="$(COL_TEST_FILES)")

test: all
	$(RUN) $(TEST_BIN) -E $(STORE_ARGS) $(TEST_ARGS)

# The B+tree's tests, whose threads share pages and the buffer
# pool's frames, built apart under the thread sanitizer, against the
# RocksDB ../../ext builds instrumented: its release build is not, and
# its handovers would read as races. The sanitizer cannot
# run with the address space randomised, hence setarch -R.
tsan:
	$(MAKE) BUILD=$(BUILD)/tsan OPTFLAGS="-O1 -g -fsanitize=thread" \
	    ROCKSDB_LIB="$(ROCKSDB_TSAN)" RUN="setarch $$(uname -m) -R" \
	    TEST_ARGS='-tc="tree*"' test

# The tests, built apart under the address and UB sanitizers, on RocksDB's
# release build, and run in parts side by side (../asan.sh).
asan:
	$(MAKE) BUILD=$(BUILD)/asan \
	    OPTFLAGS="-O1 -g -fsanitize=address,undefined" $(BUILD)/asan/test_sm2
	../asan.sh $(BUILD)/asan/test_sm2

format:
	clang-format -i $(FORMAT_FILES)

clean:
	rm -rf $(BUILD)

-include $(LIB_OBJS:.o=.d) $(TEST_OBJS:.o=.d)
