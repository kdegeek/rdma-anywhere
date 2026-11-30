# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# The engine of the provider rdmany, built as a library of its own (librdmany-engine) with its
# own verbs front, the diagnostic tools and the engine's tests. Linux and macOS.
#
#   make            static library, shared library, tools, tests
#   make check      the engine's suite on the simulated links (tests/rdmany/engine/run.sh), then
#                   make races
#   make races      tests/rdmany/engine/test_races.c over the engine's sources built with
#                   -fsanitize=thread, run with halt_on_error: any report fails it (gcc or clang
#                   with its sanitizer runtime)
#   make static     static tools for a host with no libraries
#
# Sources: this directory (the engine), phy/sim/ (the simulated links), and the user-space
# Thunderbolt link of the host (phy/thunderbolt/<host>/user/). Everything is built under
# build/engine/ at the top of the repository (OUT=... to change it).

TOP := ../..
CC ?= cc
OUT ?= $(TOP)/build/engine
UNAME := $(shell uname -s)
INC := $(TOP)/rdmany/include
# VERBS=own: the engine's own <infiniband/verbs.h> (rdma-core's layouts, rdmany/include/infiniband/),
# the default on Linux, so that the engine and its tests build where no rdma-core headers are
# installed. VERBS=system: the installed header (rdma-core's on Linux; the default on macOS); on Linux
# the engine's suite passes against rdma-core 61.0's header exactly as against its own copy.
ifeq ($(UNAME),Darwin)
VERBS ?= system
else
VERBS ?= own
endif
ifeq ($(VERBS),own)
INCS := -I$(INC)
else
INCS := -I$(OUT)/inc
INC_DEP := $(OUT)/inc/rdmany
endif
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -fPIC $(INCS) -pthread
LDLIBS += -pthread

SRCS := transport.c verbs_front.c rxpool.c backend_link.c link_route.c link_stripe.c \
	$(TOP)/phy/sim/backend_sim.c $(TOP)/phy/sim/link_sim.c
ifeq ($(UNAME),Linux)
LINK := $(TOP)/phy/thunderbolt/linux/user
SRCS += $(LINK)/tb_link_linux.c
UAPI := -I$(TOP)/rdmany/sys/linux/uapi
CFLAGS += -I$(LINK) $(UAPI)
SHLIB := $(OUT)/librdmany-engine.so
SHFLAGS := -shared -Wl,-soname,librdmany-engine.so
else
LINK := $(TOP)/phy/thunderbolt/macos/user
SRCS += $(LINK)/tb_link_macos.c
CFLAGS += -I$(LINK)
LDLIBS += -framework IOKit -framework CoreFoundation
SHLIB := $(OUT)/librdmany-engine.dylib
SHFLAGS := -dynamiclib
endif
OBJS := $(patsubst %.c,$(OUT)/obj/%.o,$(notdir $(SRCS)))
HDRS := $(wildcard $(INC)/rdmany/*.h $(INC)/infiniband/*.h $(LINK)/*.h)
DIAG := $(TOP)/tools/diag
TESTSRC := $(TOP)/tests/rdmany/engine
TOOLS := $(OUT)/rdmany_perf $(OUT)/rdmany_info $(OUT)/rdmany_relay
TESTS := $(OUT)/test_verbs $(OUT)/test_verbs_plain $(OUT)/test_layout $(OUT)/test_races
vpath %.c . $(TOP)/phy/sim $(LINK)

.PHONY: all check races static clean
all: $(OUT)/librdmany-engine.a $(SHLIB) $(TOOLS) $(TESTS)

# only the rdmany headers, so that <infiniband/verbs.h> is the system's
$(OUT)/inc/rdmany:
	@mkdir -p $(OUT)/inc
	ln -sfn $(abspath $(INC)/rdmany) $@

$(OUT)/obj/%.o: %.c $(HDRS) $(INC_DEP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/librdmany-engine.a: $(OBJS)
	$(AR) rcs $@ $^

$(SHLIB): $(OBJS)
	$(CC) $(SHFLAGS) -o $@ $^ $(LDLIBS)

# rdmany_perf refers weakly to a GPU test that is not part of this tree: Mach-O wants the absent
# symbols named.
ifeq ($(UNAME),Darwin)
PERF_WEAK := -Wl,-U,_rdmany_metal_wrap -Wl,-U,_rdmany_metal_check
endif
$(OUT)/rdmany_perf: $(DIAG)/rdmany_perf.c $(OUT)/librdmany-engine.a $(HDRS)
	$(CC) $(CFLAGS) $< $(OUT)/librdmany-engine.a -o $@ $(LDLIBS) -lm $(PERF_WEAK)

$(OUT)/rdmany_info: $(DIAG)/rdmany_info.c $(OUT)/librdmany-engine.a $(HDRS)
	$(CC) $(CFLAGS) $< $(OUT)/librdmany-engine.a -o $@ $(LDLIBS)

$(OUT)/rdmany_relay: $(DIAG)/rdmany_relay.c $(OUT)/librdmany-engine.a $(HDRS)
	$(CC) $(CFLAGS) $< $(OUT)/librdmany-engine.a -o $@ $(LDLIBS)

$(OUT)/test_%: $(TESTSRC)/test_%.c $(OUT)/librdmany-engine.a $(HDRS)
	$(CC) $(CFLAGS) $< $(OUT)/librdmany-engine.a -o $@ $(LDLIBS)

# The scenarios link a copy of the library whose cable back end also reads the tests' switches
# (RDMANY_TEST_WIN_*: 0.1's rule back, for the runs that must fail; backend_link.c, RDMANY_TESTING).
# Every other program, and the libraries themselves, are built without them: there the environment
# cannot take the protection away.
TEST_LIB := $(OUT)/librdmany-engine-testing.a
$(OUT)/obj-testing/backend_link.o: backend_link.c $(HDRS) $(INC_DEP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DRDMANY_TESTING -c $< -o $@

$(TEST_LIB): $(filter-out $(OUT)/obj/backend_link.o,$(OBJS)) $(OUT)/obj-testing/backend_link.o
	$(AR) rcs $@ $^

$(OUT)/test_verbs: $(TESTSRC)/test_verbs.c $(TEST_LIB) $(HDRS)
	$(CC) $(CFLAGS) $< $(TEST_LIB) -o $@ $(LDLIBS)

# the same scenarios on the library as built to be used: the runner checks there that the switches do nothing
$(OUT)/test_verbs_plain: $(TESTSRC)/test_verbs.c $(OUT)/librdmany-engine.a $(HDRS)
	$(CC) $(CFLAGS) $< $(OUT)/librdmany-engine.a -o $@ $(LDLIBS)

static: $(OUT)/rdmany_perf.static $(OUT)/rdmany_info.static
$(OUT)/%.static: $(DIAG)/%.c $(SRCS) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) -O2 -std=gnu11 -Wall -Wextra -static -I$(INC) -I$(LINK) $(UAPI) $< $(SRCS) -o $@ -pthread -lm

check: all
	sh $(TESTSRC)/run.sh $(OUT)
	$(MAKE) races

# whatever CFLAGS says: -O1 and ThreadSanitizer come last
races: $(OUT)/test_races_tsan
	TSAN_OPTIONS="halt_on_error=1 exitcode=66 atexit_sleep_ms=0" $(OUT)/test_races_tsan
$(OUT)/test_races_tsan: $(TESTSRC)/test_races.c $(SRCS) $(HDRS) $(INC_DEP)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -g -fno-omit-frame-pointer -fsanitize=thread -I. $< $(SRCS) -o $@ $(LDLIBS)

clean:
	rm -rf $(OUT)
