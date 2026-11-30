# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# rdma-anywhere: what can be built and checked from the top. docs/building.md has the details.
#
#   make check            the engine's suite, the Mac extension's tests, the provider glue's own
#                         test, the Linux link's suite (Linux) and the link core's model (Linux):
#                         simulated links only, no hardware, no kernel module loaded
#   make engine           the engine library, its tools and tests (Linux, macOS)
#   make kmod             the Linux kernel module against the running kernel (built, not loaded)
#   make provider-linux RDMA_CORE_BUILD=<dir> RDMA_CORE_SRC=<dir>
#                         the provider plug-in and a static tool set against an rdma-core
#                         build tree of the distribution's version
#   make check-macos [RDMA_CORE_TARBALL=<archive>]                 (macOS)
#                         the macOS gate (rdma-core/macos/check-macos.sh): the ported libibverbs
#                         made, built and tested, the provider built into it, its tests on the
#                         simulated cable, the install
#   make clean
# Everything is built under build/. Nothing is installed (packaging/README.md).
UNAME := $(shell uname -s)

.PHONY: all check engine check-engine check-glue check-linux-link check-linkcore check-tb-macos check-macos kmod provider-linux clean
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

# the Mac kernel extension's rules and its ring mode over the shared link core: user level, any host
check-tb-macos:
	$(MAKE) -C tests/phy/thunderbolt/macos check

ifeq ($(UNAME),Linux)
check: check-engine check-glue check-linux-link check-linkcore check-tb-macos
else
check: check-engine check-glue check-tb-macos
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

clean:
	rm -rf build
