# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#
# make check: the kernel-mediated rules (test_kmed) and the Mac's ring-mode sequences against the Linux link
# core compiled in place (test_mac_ring). User level, Linux or macOS, cc, warnings as errors. Also abicheck:
# the library's copy of the interface header (LIBHDR) must be byte for byte the extension's; and toolcheck:
# tools/rtbm_tool.c checked for syntax and types (on a Mac against the SDK, elsewhere against toolstub/).
#
# test_mac_ring compiles, by path and never by copy, the link core (CORE: linkcore.c, linkcore.h), its interface
# header (KHDRS: rdmany-abi.h) and the user-level model's kshim.h (KMODEL). On macOS the interface
# header's <linux/types.h> comes from $(EXT)/compat.
CORE    ?= ../../../../rdmany/linkcore
KHDRS   ?= ../../../../rdmany/sys/linux/uapi
KMODEL  ?= ../../../../tests/rdmany/linkcore
# the library's copy of rdmany_tb-macos-abi.h (two files for two build layouts, one content)
LIBHDR  ?= ../../../../phy/thunderbolt/macos/user/rdmany_tb-macos-abi.h
OUT     ?= ../../../../build/tb-macos-tests
EXT     := ../../../../phy/thunderbolt/macos/kernel
CC      ?= cc
SAN     ?= -fsanitize=address,undefined
CFLAGS  ?= -O1 -g
WARN    := -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter
COMPAT  := $(if $(filter Darwin,$(shell uname -s)),-I$(EXT)/compat,)

all: $(OUT)/test_kmed $(OUT)/test_mac_ring

$(OUT)/test_kmed: test_kmed.c $(EXT)/kmed.c $(EXT)/kmed.h $(EXT)/rdmany_tb-macos-abi.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(WARN) $(SAN) -o $@ test_kmed.c $(EXT)/kmed.c

# -I order: the model's kshim.h first (linkcore.h includes "kshim.h"); this directory's parent is never on the
# path, so the Mac kernel's kshim.h is not picked up.
$(OUT)/test_mac_ring: test_mac_ring.c $(CORE)/linkcore.c $(CORE)/linkcore.h $(KHDRS)/rdmany-abi.h $(KMODEL)/kshim.h \
		      $(EXT)/rdmany_tb-macos-abi.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(WARN) $(SAN) -pthread -I$(KMODEL) -I$(CORE) -I$(KHDRS) $(COMPAT) -o $@ test_mac_ring.c $(CORE)/linkcore.c

# shimcheck: compiles (no link, no run) the link core through the Mac kernel's kshim.h, kshim.c, kmed.c and
# the C++ shell's include pattern, against kstub/: stand-in declarations of the few Mac kernel calls, not the
# Mac SDK. It checks the shim's macros and types and the computed include of core_build.c; only a build on
# a Mac against the SDK checks the real declarations.
CXX     ?= c++
KSTUB   := -Ikstub -I$(EXT) -I$(EXT)/compat -I$(CORE) -I$(KHDRS)

shimcheck:
	@mkdir -p $(OUT)
	$(CC) $(WARN) -DKERNEL -DRTBM_CORE_C='"$(abspath $(CORE))/linkcore.c"' $(KSTUB) -c -o $(OUT)/core_build.o $(EXT)/core_build.c
	$(CC) $(WARN) -DKERNEL $(KSTUB) -c -o $(OUT)/kshim.o $(EXT)/kshim.c
	$(CC) $(WARN) -DKERNEL $(KSTUB) -c -o $(OUT)/kmed.o $(EXT)/kmed.c
	$(CXX) -std=gnu++17 -Wall -Wextra -Werror -Wno-unused-parameter -DKERNEL $(KSTUB) -c -o $(OUT)/shim_cxx.o shim_cxx.cpp

# abicheck: the two copies of the Mac interface header differ in nothing; a copy missing where LIBHDR says is
# said, not failed (another layout of the tree: point LIBHDR at it)
abicheck:
	@if [ -f "$(LIBHDR)" ]; then \
		cmp $(EXT)/rdmany_tb-macos-abi.h "$(LIBHDR)" || { echo "abicheck: $(LIBHDR) differs from $(EXT)/rdmany_tb-macos-abi.h: copy the extension's over it" >&2; exit 1; }; \
		echo "abicheck: the library's copy of rdmany_tb-macos-abi.h is the extension's"; \
	else \
		echo "abicheck: no library copy at $(LIBHDR): not compared"; \
	fi

# toolcheck: the test tool compiled for syntax and types only (nothing linked): on a Mac against the SDK's own
# headers, elsewhere against toolstub/ (stand-ins written from the calls' names and types, not Apple's headers)
TOOLSTUB := $(if $(filter Darwin,$(shell uname -s)),,-Itoolstub)

toolcheck:
	$(CC) -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -fsyntax-only $(TOOLSTUB) $(EXT)/tools/rtbm_tool.c

# laneclear-base (H4 and L15): the lane-clear scenarios built against the sources before the lane-clear fix, where they
# must fail. BASE is a tree of those sources (its rdmany/ folder: the claim before the fix); the two test files are
# copied into it and built there, test_kmed.c with base/kmed_base_laneclear.h (the fix's interface, doing nothing) and
# test_mac_ring.c with -DLANECLEAR_BASE (the back end without buf_clear). The target fails if either passes there.
BASE_MAC = $(BASE)/phy/thunderbolt/macos/kernel

laneclear-base:
	@test -n "$(BASE)" || { echo "laneclear-base: BASE=<a tree of the sources before the fix>" >&2; exit 2; }
	@mkdir -p $(BASE_MAC)/tests/base $(OUT)
	cp test_kmed.c $(BASE_MAC)/tests/test_kmed_lc.c
	cp test_mac_ring.c $(BASE_MAC)/tests/test_mac_ring_lc.c
	cp base/kmed_base_laneclear.h $(BASE_MAC)/tests/base/
	$(CC) $(CFLAGS) $(WARN) $(SAN) -c -o $(OUT)/base_kmed.o $(BASE_MAC)/kmed.c
	$(CC) $(CFLAGS) $(WARN) $(SAN) -include $(BASE_MAC)/tests/base/kmed_base_laneclear.h -c -o $(OUT)/base_test_kmed.o \
		$(BASE_MAC)/tests/test_kmed_lc.c
	$(CC) $(CFLAGS) $(SAN) -o $(OUT)/base_test_kmed $(OUT)/base_test_kmed.o $(OUT)/base_kmed.o
	$(CC) $(CFLAGS) $(WARN) $(SAN) -pthread -DLANECLEAR_BASE -I$(BASE)/tests/rdmany/linkcore \
		-I$(BASE)/rdmany/sys/linux/kernel -I$(BASE)/rdmany/sys/linux/uapi $(COMPAT) \
		-o $(OUT)/base_test_mac_ring $(BASE_MAC)/tests/test_mac_ring_lc.c $(BASE)/rdmany/linkcore/linkcore.c
	@if $(OUT)/base_test_kmed > $(OUT)/base_test_kmed.log 2>&1; then \
		echo "laneclear-base: test_kmed passed against the sources before the fix" >&2; exit 1; fi
	@grep -E '^FAIL|checks' $(OUT)/base_test_kmed.log
	@for t in t_adopt t_laneclear_ring t_rx_foreign_ring t_park_bound_ring; do \
		if $(OUT)/base_test_mac_ring $$t > $(OUT)/base_test_mac_ring.$$t.log 2>&1; then \
			echo "laneclear-base: test_mac_ring $$t passed against the sources before the fix" >&2; exit 1; fi; \
		echo "-- test_mac_ring $$t:"; grep -E '^FAIL|checks|ERROR' $(OUT)/base_test_mac_ring.$$t.log | head -40; \
	done
	@echo "laneclear-base: both fail against the sources before the fix, as they must"

# installcheck: install.sh and uninstall.sh against a fake system (install-test.sh), as a user, nothing of the machine
# touched; on a Mac or elsewhere (off a Mac, python3 stands in for PlistBuddy)
installcheck:
	sh install-test.sh

check: abicheck toolcheck all shimcheck
	$(OUT)/test_kmed
	$(OUT)/test_mac_ring

clean:
	rm -rf $(OUT)

.PHONY: all check clean shimcheck abicheck toolcheck installcheck laneclear-base
