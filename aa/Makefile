# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# aa -- roles, authentication and authorization: what every database
# of a server shares about who may do what, kept in sm's database
# pg_global, which digres links as it links sm (README.md).
#
#   make -j4          libaa.a, and the test binary
#   make test         build, then run the tests
#   make tsan         the tests under the thread sanitizer
#   make asan         the tests under the address and UB sanitizers
#   make format       clang-format include/, src/ and test/ in place
#   make clean        remove build/
#
# Setting DEBUG=1 in the environment builds -O1 -g instead of
# -O3 -DNDEBUG, as sm's levels do. The flags are recorded in
# build/flags, so changing them rebuilds everything.
#
# BUILD names where the objects go; sm's library is taken from the
# same place in ../sm, built the same way: build/tsan/libaa.a links
# ../sm/build/tsan/libsm.a, as digres's tsan and release builds want.

ifeq ($(DEBUG),1)
OPTFLAGS := -O1 -g
else
OPTFLAGS := -O3 -DNDEBUG
endif

CXX      ?= g++
CXXFLAGS ?= $(OPTFLAGS)
# The machine built for: ARCH_FLAGS (../arch.mk).
include ../arch.mk
CXXFLAGS += $(ARCH_FLAGS) -std=c++20 -fno-rtti -Wall -Wextra -Iinclude -I../sm/include \
            -I../sm/sm0/include -Isrc -MMD -MP
# RocksDB, built in ../ext: the release build's, or with make tsan
# the instrumented one.
include ../ext/ext.mk
CXXFLAGS += -I$(DOCTEST_INC)
# ty, which sm calls; the tests link it.
include ../ty/ty.mk
ROCKSDB_LIB ?= $(ROCKSDB_REL)
LDLIBS   += $(ROCKSDB_LIB) $(ROCKSDB_DEPS) -licui18n -licuuc -licudata \
            $(TY_LIB) -lpthread

BUILD := build
SM    := ../sm
SM_LIB := $(SM)/$(BUILD)/libsm.a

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

# The calls of sm that aa makes, by their C++ symbols, which the tests wrap
# to make one fail (test/sm_wrap.cc).
WRAP_SM := \
    _Z8sm_beginP12sm_session_t13sm_xctlevel_ti \
    _Z7sm_dbidP8sm_env_tPKcPm \
    _Z9sm_opendbP8sm_env_tPKcPK12sm_options_tPP12sm_session_t \
    _Z10sm_nextseqP12sm_session_tPKcPm \
    _Z16sm_cat_table_oidP12sm_session_tmPKcPmRb \
    _Z11sm_tbl_openP12sm_session_tm13sm_lockmode_tPP8sm_tbl_t \
    _Z11sm_tbl_readP8sm_tbl_tRK12sm_row_key_tPPKvPmRb \
    _Z13sm_tbl_deformP8sm_tbl_tPKvmPmPbm \
    _Z13sm_tbl_insertP8sm_tbl_tPKmPKbmPm \
    _Z13sm_tbl_updateP8sm_tbl_tRK12sm_row_key_tPKmPKbmP12sm_pin_ref_tPPKvPm \
    _Z13sm_tbl_deleteP8sm_tbl_tRK12sm_row_key_tP12sm_pin_ref_tPPKvPm \
    _Z15sm_row_scanopenP8sm_tbl_tPP13sm_row_scan_t \
    _Z14sm_row_scannxtP13sm_row_scan_tPmPPKvS1_Rb \
    _Z10sm_type_inPK9sm_type_tiPKcmPmRNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE \
    _Z11sm_type_outPK9sm_type_timRNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE \
    _Z9sm_commitP12sm_session_t

LIB      := $(BUILD)/libaa.a
TEST_BIN := $(BUILD)/test_aa

FORMAT_FILES := $(wildcard src/*.cc src/*.h test/*.cc test/*.h include/*.h)

.PHONY: all test tsan asan format clean FORCE

all: $(LIB) $(TEST_BIN)

# A target that is never up to date, for the libraries of other parts.
FORCE:

# Rebuilt from scratch, so an object whose source is gone leaves it.
$(LIB): $(LIB_OBJS)
	rm -f $@
	$(AR) rcs $@ $^

$(TEST_BIN): $(TEST_OBJS) $(LIB) $(SM_LIB) $(ROCKSDB_LIB) $(TY_LIB)
	$(CXX) $(CXXFLAGS) $(WRAP_SM:%=-Wl,--wrap=%) -o $@ $(TEST_OBJS) $(LIB) $(SM_LIB) $(LDLIBS)

# sm builds its own library; whether it is up to date is sm's to say.
# Its make runs every time (FORCE); make reads the library's time again
# after, so the tests are relinked only if it is newer (../ty/ty.mk).
ifeq ($(BUILD),build)
$(SM_LIB): FORCE
	$(MAKE) -C $(SM)
else
$(SM_LIB): FORCE
	$(MAKE) -C $(SM) BUILD=$(BUILD) OPTFLAGS='$(OPTFLAGS)' $(BUILD)/libsm.a
endif

$(BUILD)/src/%.o: src/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(BUILD)/test/%.o: test/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

test: all
	$(RUN) $(TEST_BIN) -E

# The tests again, built apart under a sanitizer, sm with them. The
# thread sanitizer cannot run with the address space randomised, hence
# setarch -R; and it takes the RocksDB built with it, or it reports
# races that RocksDB's atomics prevent.
tsan:
	$(MAKE) BUILD=$(BUILD)/tsan OPTFLAGS="-O1 -g -fsanitize=thread" \
	    ROCKSDB_LIB="$(ROCKSDB_TSAN)" RUN="setarch $$(uname -m) -R" test

asan:
	$(MAKE) BUILD=$(BUILD)/asan \
	    OPTFLAGS="-O1 -g -fsanitize=address,undefined" test

format:
	clang-format -i $(FORMAT_FILES)

clean:
	rm -rf $(BUILD)

-include $(LIB_OBJS:.o=.d) $(TEST_OBJS:.o=.d)
