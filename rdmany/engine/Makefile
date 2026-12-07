# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# The engine of the provider rdmany, built as a library of its own (librdmany-engine) with its
# own verbs front, the diagnostic tools and the engine's tests. Linux and macOS.
#
#   make            static library, shared library, tools, tests
#   make check      the engine's suite on the simulated links (tests/rdmany/engine/run.sh), then
#                   make races and make cmfuzz
#   make races      tests/rdmany/engine/test_races.c, and test_cm_races.c with the connection
#                   manager, over the engine's sources built with -fsanitize=thread, run with
#                   halt_on_error: any report fails them (gcc or clang with its sanitizer runtime)
#   make cmfuzz     the connection manager (rdmany/cm/) under random frames, and a channel closed
#                   during a destroy's grace, with AddressSanitizer and UBSan
#                   (tests/rdmany/engine/test_cm_fuzz.c, test_cm_closegrace.c)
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

SRCS := transport.c verbs_front.c rxpool.c backend_link.c link_route.c link_stripe.c link_loop.c \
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
HDRS := $(wildcard $(INC)/rdmany/*.h $(INC)/infiniband/*.h $(LINK)/*.h *.h)
# the connection manager, which the engine's suite drives over this library's verbs (tests/rdmany/engine/test_cm.h)
CMDIR := $(TOP)/rdmany/cm
CM_SRCS := $(CMDIR)/rcm.c $(CMDIR)/rcm_sys_engine.c
DIAG := $(TOP)/tools/diag
TESTSRC := $(TOP)/tests/rdmany/engine
TOOLS := $(OUT)/rdmany_perf $(OUT)/rdmany_info $(OUT)/rdmany_relay
TESTS := $(OUT)/test_verbs $(OUT)/test_verbs_plain $(OUT)/test_layout $(OUT)/test_races $(OUT)/perf_badclient
vpath %.c . $(TOP)/phy/sim $(LINK)

.PHONY: all check races cmfuzz static clean check-makefile makefile-parsed print-srcs kextcheck testing-shlib \
	check-plain-levels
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

# The scenarios link a copy of the library built with the tests' switches and hooks (RDMANY_TESTING): the
# cable back end and the lanes (the receive-window checks off for the runs that must fail, the resend stage's hooks), the
# verbs front (request numbers, the extended queue pair's and the shared receive queues' switches), the
# transport (forged records), and the host's link (faults on the frames it receives). Every other program, and
# the libraries themselves, are built without them: there the environment cannot take the protection away, nor
# make the library forge.
TEST_LIB := $(OUT)/librdmany-engine-testing.a
TEST_SRCS := backend_link.c verbs_front.c transport.c link_stripe.c
ifeq ($(UNAME),Darwin)
TEST_SRCS += tb_link_macos.c
else
TEST_SRCS += tb_link_linux.c
endif
TEST_OBJS := $(patsubst %.c,$(OUT)/obj-testing/%.o,$(TEST_SRCS))
$(OUT)/obj-testing/%.o: %.c $(HDRS) $(INC_DEP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DRDMANY_TESTING -c $< -o $@

$(TEST_LIB): $(filter-out $(patsubst %.c,$(OUT)/obj/%.o,$(TEST_SRCS)),$(OBJS)) $(TEST_OBJS)
	$(AR) rcs $@ $^

# The same testing copy as a shared library, made only when asked for by name (testing-shlib): never by all, never
# installed (nothing in this tree installs it). For the libfabric provider's scenarios that open the engine by path
# with two devices sharing their GID 0 (integrations/libfabric/tests/run-sim.sh, SHARED_GID0; make check-libfabric).
ifeq ($(UNAME),Darwin)
TEST_SHLIB := $(OUT)/librdmany-engine-testing.dylib
TEST_SHFLAGS := -dynamiclib
else
TEST_SHLIB := $(OUT)/librdmany-engine-testing.so
TEST_SHFLAGS := -shared -Wl,-soname,librdmany-engine-testing.so
endif
testing-shlib: $(TEST_SHLIB)
$(TEST_SHLIB): $(filter-out $(patsubst %.c,$(OUT)/obj/%.o,$(TEST_SRCS)),$(OBJS)) $(TEST_OBJS)
	$(CC) $(TEST_SHFLAGS) -o $@ $^ $(LDLIBS)

# (RDMANY_TESTING also in the program: its scenarios of a hostile writer call the testing copy's entry)
$(OUT)/test_verbs: $(TESTSRC)/test_verbs.c $(TESTSRC)/test_cm.h $(TEST_LIB) $(HDRS) $(CM_SRCS) $(wildcard $(CMDIR)/*.h)
	$(CC) $(CFLAGS) -DRDMANY_TEST_CM -DRDMANY_TESTING -I$(CMDIR) $< $(CM_SRCS) $(TEST_LIB) -o $@ $(LDLIBS)

# the same scenarios on the library as built to be used: the runner checks there that the switches do nothing, and
# the scenarios of a hostile writer, which need the testing copy's entry, say so and pass
$(OUT)/test_verbs_plain: $(TESTSRC)/test_verbs.c $(OUT)/librdmany-engine.a $(HDRS)
	$(CC) $(CFLAGS) $< $(OUT)/librdmany-engine.a -o $@ $(LDLIBS)

static: $(OUT)/rdmany_perf.static $(OUT)/rdmany_info.static
$(OUT)/%.static: $(DIAG)/%.c $(SRCS) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) -O2 -std=gnu11 -Wall -Wextra -static -I$(INC) -I$(LINK) $(UAPI) $< $(SRCS) -o $@ -pthread -lm

check: check-makefile all $(OUT)/test_verbs_asan $(OUT)/rdmany_perf_asan
	sh $(TESTSRC)/run.sh $(OUT)
	$(MAKE) races
	$(MAKE) cmfuzz
	$(MAKE) check-plain-levels
	$(if $(KEXT_IN_CHECK),$(MAKE) kextcheck)

# GNU make only warns when two rules give one target a recipe, and builds it with the later one: a test built
# without its flags then passes with none of its scenarios run. check refuses such a Makefile.
check-makefile:
	@if $(MAKE) --no-print-directory -s makefile-parsed 2>&1 >/dev/null | grep -E 'overriding recipe|ignoring old recipe'; \
	then echo "rdmany/engine/Makefile: two recipes for one target, of which make keeps the last"; exit 1; fi
makefile-parsed: ;

# a client of rdmany_perf's listener whose parameters are out of range (tests/rdmany/engine/run.sh,
# perf_badclients); it needs no library
$(OUT)/perf_badclient: $(TESTSRC)/perf_badclient.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $< -o $@

# rdmany_perf under AddressSanitizer with the suite's switch (RDMANY_TESTING: RDMANY_TEST_PERF_NO_NSIZES_CLAMP), for its
# row and its run that must fail (tests/rdmany/engine/run.sh, perf_badclients); not in all
$(OUT)/rdmany_perf_asan: $(DIAG)/rdmany_perf.c $(TEST_LIB) $(HDRS)
	$(CC) $(CFLAGS) -O1 -g -fno-omit-frame-pointer -fsanitize=address -DRDMANY_TESTING $< $(TEST_LIB) \
		-o $@ $(LDLIBS) -lm $(PERF_WEAK)

# test_verbs under AddressSanitizer: the scenarios and the library's sources with the suite's switches
# (RDMANY_TESTING), no connection manager. For a run that must fail by a use of freed memory: built without the
# sanitizer, such a run walks freed memory and may spin for ever or fail anywhere; with it, it stops at the first bad
# access, and the sanitizer's line is the reason it names (tests/rdmany/engine/run.sh, must_fail --sanitizer).
# Whatever CFLAGS says, -O1 and the sanitizer come last.
$(OUT)/test_verbs_asan: $(TESTSRC)/test_verbs.c $(SRCS) $(HDRS) $(INC_DEP)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -g -fno-omit-frame-pointer -fsanitize=address -DRDMANY_TESTING -I. $< $(SRCS) -o $@ $(LDLIBS)

# whatever CFLAGS says: -O1 and ThreadSanitizer come last
races: $(OUT)/test_races_tsan $(OUT)/test_cm_races_tsan
	TSAN_OPTIONS="halt_on_error=1 exitcode=66 atexit_sleep_ms=0" $(OUT)/test_races_tsan
	TSAN_OPTIONS="halt_on_error=1 exitcode=66 atexit_sleep_ms=0" $(OUT)/test_cm_races_tsan
$(OUT)/test_races_tsan: $(TESTSRC)/test_races.c $(SRCS) $(HDRS) $(INC_DEP)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -g -fno-omit-frame-pointer -fsanitize=thread -I. $< $(SRCS) -o $@ $(LDLIBS)
# the connection manager's destroy against another thread's GET_EVENT (tests/rdmany/engine/test_cm_races.c), over
# the manager and this library's sources
$(OUT)/test_cm_races_tsan: $(TESTSRC)/test_cm_races.c $(SRCS) $(HDRS) $(INC_DEP) $(CM_SRCS) $(wildcard $(CMDIR)/*.h)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -g -fno-omit-frame-pointer -fsanitize=thread -DRDMANY_TESTING -I. -I$(CMDIR) $< \
		$(SRCS) $(CM_SRCS) -o $@ $(LDLIBS)

# the connection manager under random frames for a bounded time, with AddressSanitizer and UBSan over the
# manager and this library's sources: any report fails it
cmfuzz: $(OUT)/test_cm_fuzz_asan $(OUT)/test_cm_closegrace_asan
	ASAN_OPTIONS="halt_on_error=1 detect_leaks=0" UBSAN_OPTIONS="halt_on_error=1 print_stacktrace=1" \
		$(OUT)/test_cm_fuzz_asan
	ASAN_OPTIONS="halt_on_error=1 detect_leaks=0" UBSAN_OPTIONS="halt_on_error=1 print_stacktrace=1" \
		$(OUT)/test_cm_closegrace_asan
$(OUT)/test_cm_fuzz_asan: $(TESTSRC)/test_cm_fuzz.c $(SRCS) $(HDRS) $(INC_DEP) $(CM_SRCS) $(wildcard $(CMDIR)/*.h)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all \
		-DRDMANY_TESTING -I. -I$(CMDIR) $< $(SRCS) $(CM_SRCS) -o $@ $(LDLIBS)
# a channel closed under a destroy waiting in its grace (tests/rdmany/engine/test_cm_closegrace.c; RDMANY_TESTING for
# the grace's test bound)
$(OUT)/test_cm_closegrace_asan: $(TESTSRC)/test_cm_closegrace.c $(SRCS) $(HDRS) $(INC_DEP) $(CM_SRCS) $(wildcard $(CMDIR)/*.h)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all \
		-DRDMANY_TESTING -I. -I$(CMDIR) $< $(SRCS) $(CM_SRCS) -o $@ $(LDLIBS)

# the library's sources, as absolute paths (rdma-core/linux/build-rdmacm.sh builds them over the simulation)
print-srcs:
	@echo $(abspath $(SRCS))

# The library as built to be used, at every optimisation level, names none of the test switches and entry points
# that make it forge (the same row as the provider's: verdicts.sh, no_forging_names, against the testing copy, which
# must name them all). Each level is built apart, under $(OUT)/plain<level>.
PLAIN_LEVELS := -O0 -O1 -O2 -O3 -Os
check-plain-levels: $(TEST_LIB)
	@for o in $(PLAIN_LEVELS); do \
		env CFLAGS="$$o -g" $(MAKE) --no-print-directory -s OUT=$(abspath $(OUT))/plain$$o \
			$(abspath $(OUT))/plain$$o/librdmany-engine.a || exit 1; \
		sh -c '. "$$0/verdicts.sh"; no_forging_names "$$1" "$$2"' $(TESTSRC) $(TEST_LIB) \
			$(abspath $(OUT))/plain$$o/librdmany-engine.a || exit 1; \
	done; echo "check-plain-levels: no forging switch at $(PLAIN_LEVELS)"

# The Mac link's open against a fake extension (tests/phy/thunderbolt/macos/user/test_kext_claim.c: the link's
# tb_link_macos.c included whole, the extension's calls answered by the test): on Linux over stand-in declarations of
# the macOS calls it makes (its stub/ folder, not Apple's headers), on a Mac over the SDK. Part of check on both
# (KEXT_IN_CHECK); rdma-core/macos/check-macos.sh gives its make check KEXT_IN_CHECK= and runs make kextcheck on its
# own. Built as the suite's copy (RDMANY_TESTING): its runs that must fail take a switch of that build only.
KEXTDIR := $(TOP)/phy/thunderbolt/macos/user
KEXTTEST := $(TOP)/tests/phy/thunderbolt/macos/user
ifeq ($(UNAME),Darwin)
KEXT_TEST_FLAGS := -I$(KEXTDIR)
KEXT_TEST_LIBS := -framework IOKit -framework CoreFoundation
else
KEXT_TEST_FLAGS := -D__APPLE__ -I$(KEXTTEST)/stub -I$(KEXTDIR)
KEXT_TEST_LIBS :=
endif
KEXT_IN_CHECK := 1
kextcheck: $(OUT)/test_kext_claim
	sh $(KEXTTEST)/kext_run.sh $(OUT)
$(OUT)/test_kext_claim: $(KEXTTEST)/test_kext_claim.c $(KEXTDIR)/tb_link_macos.c $(HDRS) $(INC_DEP) \
		$(wildcard $(KEXTDIR)/*.h) $(wildcard $(KEXTTEST)/stub/*/*.h)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -DRDMANY_TESTING $(KEXT_TEST_FLAGS) $< -o $@ $(LDLIBS) $(KEXT_TEST_LIBS)

clean:
	rm -rf $(OUT)
