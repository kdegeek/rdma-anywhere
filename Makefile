# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# rdma-anywhere: what can be built and checked from the top. docs/building.md has the details.
#
#   make check            the engine's suite with its thread-sanitizer run and the connection
#                         manager's fuzzer, the Mac extension's tests, the provider glue's own
#                         tests, the Linux link's suite and its thread-sanitizer run (Linux), the
#                         link core's model (Linux): simulated links only, no hardware, no kernel
#                         module loaded
#   make check-rdma-core RDMA_CORE_BUILD=<dir> RDMA_CORE_SRC=<dir>                  (Linux)
#                         the provider against an rdma-core built with -DENABLE_STATIC=1: the
#                         plug-in and the static set, its policy program run; librdmacm with the
#                         connection manager, its scenarios run over the simulation
#   make check-libfabric LIBFABRIC_SRC=<dir> LIBFABRIC_BUILD=<dir> LIBFABRIC_LIB=<dir> FABTESTS=<dir>
#                         the libfabric provider built, and fabtests over it on the simulated
#                         cable (integrations/libfabric/tests/run-sim.sh and run-sim-kill.sh)
#   make engine           the engine library, its tools and tests (Linux, macOS)
#   make kmod             the Linux kernel module against the running kernel (built, not loaded)
#   make provider-linux RDMA_CORE_BUILD=<dir> RDMA_CORE_SRC=<dir>
#                         the provider plug-in and a static tool set against an rdma-core
#                         build tree of the distribution's version
#   make check-macos [RDMA_CORE_TARBALL=<archive>]                 (macOS)
#                         the macOS gate (rdma-core/macos/check-macos.sh): the ported libibverbs
#                         made, built and tested, the provider built into it, its tests on the
#                         simulated cable, the install
#   make check-env-page   docs/environment.md against this system's plain binaries (after the checks above)
#   make clean
# Everything is built under build/. Nothing is installed (packaging/README.md).
UNAME := $(shell uname -s)

.PHONY: all check engine check-engine check-glue check-linux-link check-linkcore check-tb-macos check-hooks check-macos check-rdma-core check-libfabric check-env-page kmod provider-linux clean
all: engine

engine:
	$(MAKE) -C rdmany/engine

check-engine:
	$(MAKE) -C rdmany/engine check

check-linux-link:
	$(MAKE) -C phy/thunderbolt/linux check

check-linkcore:
	$(MAKE) -C tests/rdmany/linkcore check

# the provider glue's table of links (no rdma-core needed), plain and under the thread sanitizer
check-glue:
	$(MAKE) -C tests/rdmany/verbs check

# the commit guard's narrow word allowances against their own cases
check-hooks:
	python3 -I tools/hooks/word_allow.py

# the Mac kernel extension's rules and its ring mode over its own copy of the link core (0.2): user level, any host
check-tb-macos:
	$(MAKE) -C tests/phy/thunderbolt/macos check

ifeq ($(UNAME),Linux)
check: check-engine check-glue check-linux-link check-linkcore check-tb-macos check-hooks
else
check: check-engine check-glue check-tb-macos check-hooks
endif

# ---- macOS: the gate of the port, the provider in it and its tests (rdma-core/macos/check-macos.sh)
check-macos:
	@test "$(UNAME)" = Darwin || { echo "check-macos: for macOS"; exit 1; }
	sh rdma-core/macos/check-macos.sh $(if $(RDMA_CORE_TARBALL),--tarball $(RDMA_CORE_TARBALL))

kmod:
	$(MAKE) -C rdmany/sys/linux/kernel

provider-linux:
	@test -n "$(RDMA_CORE_BUILD)" -a -n "$(RDMA_CORE_SRC)" || \
		{ echo "give RDMA_CORE_BUILD=<rdma-core build tree> RDMA_CORE_SRC=<its source tree>"; exit 1; }
	sh rdma-core/linux/build-provider.sh $(RDMA_CORE_BUILD) $(RDMA_CORE_SRC) build/provider-linux

# ---- Linux: the provider against rdma-core, and librdmacm with the connection manager. The provider's
# scenarios program is built but not run here: it needs the module loaded with its software cable
# (docs/building.md, "What each check covers")
check-rdma-core: provider-linux
	@test "$(UNAME)" = Linux || { echo "check-rdma-core: for Linux (on macOS: make check-macos)"; exit 1; }
	cd build/provider-linux && ./policy
	sh rdma-core/linux/build-rdmacm.sh $(RDMA_CORE_BUILD) $(RDMA_CORE_SRC) $(CURDIR)/build/rdmacm $(CURDIR)/build/provider-linux

# ---- the libfabric provider (Linux, macOS): built against a libfabric release (integrations/libfabric/fetch.sh
# fetches and configures the one upstream.conf names), then libfabric's fabtests over it on the simulated cable
check-libfabric: engine
	@test -n "$(LIBFABRIC_SRC)" -a -n "$(LIBFABRIC_BUILD)" -a -n "$(LIBFABRIC_LIB)" -a -n "$(FABTESTS)" || \
		{ echo "give LIBFABRIC_SRC=<release source> LIBFABRIC_BUILD=<its build tree> LIBFABRIC_LIB=<dir of libfabric.so.1> FABTESTS=<dir of the fi_* programs>"; exit 1; }
	$(MAKE) -C integrations/libfabric LIBFABRIC_SRC=$(LIBFABRIC_SRC) LIBFABRIC_BUILD=$(LIBFABRIC_BUILD)
	FABTESTS=$(FABTESTS) LIBFABRIC_LIB=$(LIBFABRIC_LIB) PLUGIN_DIR=$(CURDIR)/build/libfabric-provider \
		ENGINE_LIB=$(CURDIR)/build/engine/librdmany-engine.$(if $(filter Darwin,$(UNAME)),dylib,so) LOGDIR=$(CURDIR)/build/libfabric-sim \
		sh integrations/libfabric/tests/run-sim.sh > build/libfabric-sim.log 2>&1; \
		rc=$$?; tail -3 build/libfabric-sim.log; grep -q 'SERIES PASS' build/libfabric-sim.log && [ $$rc = 0 ]
	FABTESTS=$(FABTESTS) LIBFABRIC_LIB=$(LIBFABRIC_LIB) PLUGIN_DIR=$(CURDIR)/build/libfabric-provider \
		ENGINE_LIB=$(CURDIR)/build/engine/librdmany-engine.$(if $(filter Darwin,$(UNAME)),dylib,so) LOGDIR=$(CURDIR)/build/libfabric-kill \
		sh integrations/libfabric/tests/run-sim-kill.sh > build/libfabric-kill.log 2>&1; \
		rc=$$?; tail -3 build/libfabric-kill.log; grep -q 'SERIES PASS' build/libfabric-kill.log && [ $$rc = 0 ]
	$(MAKE) -C rdmany/engine testing-shlib
	SHARED_GID0=1 FABTESTS=$(FABTESTS) LIBFABRIC_LIB=$(LIBFABRIC_LIB) PLUGIN_DIR=$(CURDIR)/build/libfabric-provider \
		ENGINE_LIB=$(CURDIR)/build/engine/librdmany-engine-testing.$(if $(filter Darwin,$(UNAME)),dylib,so) LOGDIR=$(CURDIR)/build/libfabric-shared \
		sh integrations/libfabric/tests/run-sim.sh > build/libfabric-shared.log 2>&1; \
		rc=$$?; tail -3 build/libfabric-shared.log; grep -q 'SERIES PASS' build/libfabric-shared.log && [ $$rc = 0 ]

# ---- docs/environment.md against the strings of this system's plain binaries (tools/hooks/env_page.py): run after
# make check, make check-rdma-core and make check-libfabric, whose plain builds it reads (never a testing copy); its
# two must-fails first (a variable taken out of the page, an invented one added), then the check
ENV_PAGE_BINS = build/engine/librdmany-engine.so build/engine/rdmany_perf build/engine/rdmany_info \
	build/engine/rdmany_relay $(wildcard build/provider-linux/librdmany-rdmav*.so) \
	$(wildcard build/libfabric-provider/librdmany-fi.so build/libfabric-provider/rdmany-muxd) $(wildcard build/rdmacm/lib/librdmacm.so*) \
	$(wildcard build/provider-linux/rdmany_devinfo build/provider-linux/rdmany_devtest build/provider-linux/rdmany_perf)
check-env-page:
	@test "$(UNAME)" = Linux || { echo "check-env-page: for Linux (on macOS: make check-macos)"; exit 1; }
	python3 tools/hooks/env_page.py --self-test docs/environment.md linux $(ENV_PAGE_BINS)

clean:
	rm -rf build
