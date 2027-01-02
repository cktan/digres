# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# rel/Makefile -- build the rel test driver.

CXX      ?= g++
# As the levels': DEBUG=1, -O1 -g; otherwise -O3 -DNDEBUG.
ifeq ($(DEBUG),1)
OPTFLAGS ?= -O1 -g
else
OPTFLAGS ?= -O3 -DNDEBUG
endif
CXXFLAGS ?= $(OPTFLAGS)
# The machine built for: ARCH_FLAGS (../../arch.mk).
include ../../arch.mk
CXXFLAGS += $(ARCH_FLAGS) -std=c++20 -fno-rtti -Wall -Wextra -I../include -I../sm0/include -I/usr/local/include -Isrc -MMD -MP
# RocksDB, the release build ../../ext makes.
include ../../ext/ext.mk
# ty, which sm1's threads call; this level's tests link it.
include ../../ty/ty.mk
CXXFLAGS += -I$(TY_INC) -I$(DOCTEST_INC)
LDLIBS   += -L/usr/local/lib -ljanet $(ROCKSDB_REL) $(ROCKSDB_DEPS) -licui18n -licuuc -licudata $(TY_LIB) -lpthread -ldl -lm

BUILD    ?= ../build
OBJDIR   := $(BUILD)/rel_obj
BIN      := $(BUILD)/rel
SRCS     := src/main.cc src/rel_catalog.cc src/rel_types.cc src/rel_ops.cc
OBJS     := $(SRCS:src/%.cc=$(OBJDIR)/%.o)
# The tests of sm.h in C++: what a script cannot express.
API_TEST := $(BUILD)/rel_test_api
API_OBJ  := $(OBJDIR)/test/test_api.o
DEPS     := $(OBJS:.o=.d) $(API_OBJ:.o=.d)

.PHONY: all clean test format

all: $(BIN) $(API_TEST)

# The compiler and flags, recorded as the levels record theirs, so a
# change of DEBUG rebuilds the driver.
FLAGS      := $(CXX) $(CXXFLAGS)
FLAGS_FILE := $(OBJDIR)/flags
$(shell mkdir -p $(OBJDIR); \
        [ "$$(cat $(FLAGS_FILE) 2>/dev/null)" = '$(FLAGS)' ] || \
        echo '$(FLAGS)' > $(FLAGS_FILE))

$(OBJDIR)/%.o: src/%.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(API_OBJ): test/test_api.cc $(FLAGS_FILE)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# libsm.a is the storage Makefile's (../Makefile), which knows the
# levels' sources: ask it to refresh the archive before the link, so
# a standalone "make -C sm/rel test" never pairs a rebuilt libty with a
# stale archive. ../Makefile sets SM_LIB_FRESH, as it has just built
# the archive; a BUILD of another place is the caller's to refresh.
ifneq ($(SM_LIB_FRESH),1)
ifeq ($(BUILD),../build)
.PHONY: sm_lib
sm_lib:
	$(MAKE) -C .. build/libsm.a
$(BUILD)/libsm.a: sm_lib ;
endif
endif

$(BIN): $(OBJS) $(BUILD)/libsm.a $(ROCKSDB_REL) $(TY_LIB)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(OBJS) $(BUILD)/libsm.a $(LDLIBS)

$(API_TEST): $(API_OBJ) $(BUILD)/libsm.a $(ROCKSDB_REL) $(TY_LIB)
	$(CXX) -o $@ $(API_OBJ) $(BUILD)/libsm.a $(LDLIBS)

# The tests that count on a debug build's smaller Column Store limits
# (../../BUILDING.md): a release build skips them.
DEBUG_ONLY := test/test_colannex.rel
ifeq ($(DEBUG),1)
TESTS := $(sort $(wildcard test/*.rel))
else
TESTS := $(filter-out $(DEBUG_ONLY),$(sort $(wildcard test/*.rel)))
endif
# STORE=col runs only the Column Store's tests, test_col*.rel, STORE=row
# all the others, and neither all of them (../../TESTING.md).
ifeq ($(STORE),col)
TESTS := $(filter test/test_col%,$(TESTS))
endif
ifeq ($(STORE),row)
TESTS := $(filter-out test/test_col%,$(TESTS))
endif

# The tests run REL_JOBS at a time: most of a test's time is waiting for
# the disk. Each test has a directory of its own, REL_TMP, which it makes
# its databases under: runs side by side, by one user or two, do not meet.
# A test's output is printed at once when it ends, so that the outputs do
# not mix. The directories are removed after a run that passes, kept after
# one that fails, for a look.
REL_JOBS ?= 4
test: $(BIN) $(API_TEST)
	@mkdir -p test
	@[ "$(STORE)" = col ] || $(API_TEST)
	@REL_BASE=$$(mktemp -d "$${TMPDIR:-/tmp}/sm_rel_test.XXXXXX") && \
	export REL_BASE && \
	printf '%s\n' $(TESTS) | xargs -P $(REL_JOBS) -I{} sh -c ' \
		t={}; \
		[ -f "$$t" ] || exit 0; \
		d="$$REL_BASE/$$(basename $$t .rel)"; \
		mkdir -p "$$d"; \
		if REL_TMP="$$d" $(BIN) $$t > "$$d.log" 2>&1; then rc=0; else rc=1; fi; \
		{ echo "Running $$t..."; cat "$$d.log"; \
		  [ $$rc -eq 0 ] || echo "$$t: FAILED; kept $$d"; } > "$$d.out"; \
		cat "$$d.out"; \
		[ $$rc -eq 0 ] || exit 255' && \
	rm -rf "$$REL_BASE"
	@echo "All rel tests passed."

format:
	clang-format -i src/*.cc src/*.h test/*.cc

clean:
	rm -rf $(OBJDIR) $(BIN) $(API_TEST)

-include $(DEPS)
