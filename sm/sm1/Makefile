# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# sm -- build the storage manager library and its tests.
#
#   make -j4          libsm1.a, the test binaries, the examples, and
#                     the lock table's benchmark
#   make test         build, then run every test, script, and example
#   make accept       take the scenario transcripts as expected
#   make tsan         the tests of threads together, under the thread sanitizer
#   make asan         the tests and scenarios under the address and UB sanitizers
#   make format       clang-format src/, test/, example/ and bench/ in place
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
#
# include/sm1.h is aligned by hand and is not formatted.

# DEBUG=1: no optimization, the symbols, and assert(); otherwise -O3
# with NDEBUG, so assert() is compiled out.
ifeq ($(DEBUG),1)
OPTFLAGS := -O1 -g
else
OPTFLAGS := -O3 -DNDEBUG
endif

CXX      ?= g++
CXXFLAGS ?= $(OPTFLAGS)
BUILD    := build
# sm0, level 0: the error state, the log hook, the helpers, and
# the system services (sm_sys.h).
SM0      := ../sm0
SM0_LIB  := $(SM0)/$(BUILD)/libsm0.a
# RocksDB, built in ../../ext: its headers, and the library a link
# takes, the release build's, or under make tsan the sanitizer's.
include ../../ext/ext.mk
# ty, which sm's threads give an alloc function (src/ty_thread.cc).
include ../../ty/ty.mk
ROCKSDB_LIB ?= $(ROCKSDB_REL)

# The machine built for: ARCH_FLAGS (../../arch.mk).
include ../../arch.mk
CXXFLAGS += $(ARCH_FLAGS) -std=c++20 -fno-rtti -Wall -Wextra -Iinclude -I../include \
            -I$(SM0)/include -I$(ROCKSDB_INC) -I$(TY_INC) -I$(DOCTEST_INC) \
            -Isrc -MMD -MP
LDLIBS   += $(SM0_LIB) $(ROCKSDB_LIB) $(ROCKSDB_DEPS) $(TY_LIB) -lpthread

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
MVCC_SRCS := $(wildcard mvcc/*.cc)
MVCC_OBJS := $(MVCC_SRCS:mvcc/%.cc=$(BUILD)/mvcc/%.o)
DRV_SRCS  := $(wildcard mvcc/driver/*.cc)
DRV_OBJS  := $(DRV_SRCS:mvcc/driver/%.cc=$(BUILD)/drvobj/%.o)
EX_SRCS   := $(wildcard example/*.cc)
EX_OBJS   := $(EX_SRCS:example/%.cc=$(BUILD)/example/%.o)
EX_BINS   := $(EX_SRCS:example/%.cc=$(BUILD)/example/%)
# The lock table's benchmark, linked with the table alone: it
# needs nothing else of sm1 (src/locktab.h).
BENCH_BIN := $(BUILD)/bench/locktab_bench
BENCH_OBJ := $(BUILD)/bench/locktab_bench.o

LIB       := $(BUILD)/libsm1.a
TEST_BIN  := $(BUILD)/test_sm1
MVCC_BIN  := $(BUILD)/mvcc_tests
DRIVER    := $(BUILD)/mvcc_driver

# Where an example puts its home directory when make runs it.
EX_HOME := $(BUILD)/example-home

# The scenario scripts, their transcripts, and what is expected.
SCRIPTS     := $(wildcard mvcc/in/*.t)
SCRIPT_OUT  := mvcc/out
SCRIPT_GOOD := mvcc/good

FORMAT_FILES := $(wildcard src/*.cc src/*.h test/*.cc test/*.h mvcc/*.cc \
                          mvcc/*.h mvcc/driver/*.cc mvcc/driver/*.h \
                          example/*.cc bench/*.cc include/sm1_*.h)

.PHONY: all test tsan asan scenarios accept format clean FORCE

# Keep the example objects: make deletes chained intermediates.
.SECONDARY: $(EX_OBJS)

all: $(LIB) $(TEST_BIN) $(MVCC_BIN) $(DRIVER) $(EX_BINS) $(BENCH_BIN)

# A target that is never up to date, for the libraries of other parts.
FORCE:

# Rebuilt from scratch, so an object whose source is gone leaves it.
$(LIB): $(LIB_OBJS)
	rm -f $@
	$(AR) rcs $@ $^

# sm0's Makefile decides whether its library is up to date. It runs every
# time (FORCE); make reads the library's time again after, so what links
# it is relinked only if it is newer (../../ty/ty.mk).
$(SM0_LIB): FORCE
	$(MAKE) -C $(SM0) $(BUILD)/libsm0.a

# Every object includes RocksDB's headers, which must be unpacked first.
$(LIB_OBJS) $(TEST_OBJS) $(MVCC_OBJS) $(DRV_OBJS) $(EX_OBJS) $(BENCH_OBJ): \
    | $(ROCKSDB_SRC)

$(TEST_BIN): $(TEST_OBJS) $(LIB) $(SM0_LIB) $(ROCKSDB_LIB) $(TY_LIB)
	$(CXX) $(CXXFLAGS) -o $@ $(TEST_OBJS) $(LIB) $(LDLIBS)

$(MVCC_BIN): $(MVCC_OBJS) $(LIB) $(SM0_LIB) $(ROCKSDB_LIB) $(TY_LIB)
	$(CXX) $(CXXFLAGS) -o $@ $(MVCC_OBJS) $(LIB) $(LDLIBS)

$(DRIVER): $(DRV_OBJS) $(LIB) $(SM0_LIB) $(ROCKSDB_LIB) $(TY_LIB)
	$(CXX) $(CXXFLAGS) -o $@ $(DRV_OBJS) $(LIB) $(LDLIBS)

$(BUILD)/drvobj/%.o: mvcc/driver/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILD)/mvcc/%.o: mvcc/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -Imvcc -c -o $@ $<

$(BUILD)/example/%: $(BUILD)/example/%.o $(LIB) $(SM0_LIB) $(ROCKSDB_LIB) $(TY_LIB)
	$(CXX) $(CXXFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/example/%.o: example/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BENCH_BIN): $(BENCH_OBJ) $(BUILD)/src/locktab.o
	$(CXX) $(CXXFLAGS) -o $@ $^ -lpthread

$(BUILD)/bench/%.o: bench/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# The flags it is built with, which build_flags() reports.
$(BUILD)/src/env.o: CXXFLAGS += -D'SM1_BUILD_FLAGS="$(strip $(OPTFLAGS) $(ARCH_FLAGS))"'

$(BUILD)/src/%.o: src/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILD)/test/%.o: test/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# Each example runs on a home directory of its own, made fresh
# so that a run never inherits an older format version.
test: all scenarios
	$(TEST_BIN) -E
	$(MVCC_BIN) -E
	@mkdir -p $(EX_HOME)
	@for ex in $(EX_BINS); do \
	  home=$(EX_HOME)/$$(basename $$ex); \
	  rm -rf $$home; \
	  echo "run $$ex"; \
	  $$ex $$home >/dev/null || exit 1; \
	done

# Run every scenario script and diff its transcript against the
# expected one. A difference is a failure: mvcc/good is the
# claim, mvcc/out is what the engine did. Each runs twice, on
# versioned stores and on chained ones (DRIVER.md §7), against the
# one expected transcript.
# The scenarios run MVCC_JOBS at a time (mvcc/scenarios.sh): each run of
# the driver has a home directory of its own. A step that blocks waits
# 250 ms in the driver, with the cores idle, so more jobs than cores run.
MVCC_JOBS ?= 16
scenarios: $(DRIVER)
	@mvcc/scenarios.sh $(DRIVER) $(SCRIPT_OUT) $(SCRIPT_GOOD) $(MVCC_JOBS) \
	    $(SCRIPTS)

# Take the current transcripts as expected. Never run by
# "make test": accepting a transcript is a deliberate act.
accept: $(DRIVER)
	@mkdir -p $(SCRIPT_OUT) $(SCRIPT_GOOD)
	@for f in $(SCRIPTS); do \
	  b=$$(basename $$f .t); \
	  $(DRIVER) $$f > $(SCRIPT_OUT)/$$b.out; \
	  cp $(SCRIPT_OUT)/$$b.out $(SCRIPT_GOOD)/$$b.out; \
	done
	@echo "accepted $(words $(SCRIPTS)) transcripts into $(SCRIPT_GOOD)"

format:
	clang-format -i $(FORMAT_FILES)

clean:
	rm -rf $(BUILD)

-include $(LIB_OBJS:.o=.d) $(TEST_OBJS:.o=.d) $(MVCC_OBJS:.o=.d) \
        $(DRV_OBJS:.o=.d) $(EX_OBJS:.o=.d) $(BENCH_OBJ:.o=.d)

# The tests that run sm1's threads together, under the thread sanitizer,
# on a RocksDB built with it, as sm3's are. The sanitizer cannot run with
# the address space randomised.
TSAN_TESTS := the row reaper reaps beside writers*
tsan:
	$(MAKE) BUILD=$(BUILD)/tsan OPTFLAGS="-O1 -g -fsanitize=thread" \
	    ROCKSDB_LIB="$(ROCKSDB_TSAN)" $(BUILD)/tsan/test_sm1
	setarch $$(uname -m) -R $(BUILD)/tsan/test_sm1 -E -tc="$(TSAN_TESTS)"

# The tests and the scenarios, built apart under the address and UB
# sanitizers, on RocksDB's release build. The tests run in parts side by
# side (../asan.sh). The transcripts go apart from those of make test.
ASAN := $(BUILD)/asan
asan:
	$(MAKE) BUILD=$(ASAN) OPTFLAGS="-O1 -g -fsanitize=address,undefined" \
	    $(ASAN)/test_sm1 $(ASAN)/mvcc_tests $(ASAN)/mvcc_driver
	../asan.sh $(ASAN)/test_sm1
	../asan.sh $(ASAN)/mvcc_tests
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 mvcc/scenarios.sh \
	    $(ASAN)/mvcc_driver $(ASAN)/mvcc-out $(SCRIPT_GOOD) $(MVCC_JOBS) \
	    $(SCRIPTS)
