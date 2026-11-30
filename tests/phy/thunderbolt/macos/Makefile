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
KMODEL  ?= ../../../rdmany/linkcore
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

check: abicheck toolcheck all shimcheck
	$(OUT)/test_kmed
	$(OUT)/test_mac_ring

clean:
	rm -rf $(OUT)

.PHONY: all check clean shimcheck abicheck toolcheck
