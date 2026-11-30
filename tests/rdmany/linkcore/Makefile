# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# The link core (rdmany/linkcore/linkcore.c) in user space, over the software cable
# (phy/soft/linux/hw_soft.c) as a model of a controller, with kshim.h standing in for the few
# kernel services they use.
#   make check
TOP := ../../..
L := $(TOP)/rdmany/linkcore
S := $(TOP)/phy/soft/linux
OUT ?= $(TOP)/build/linkcore
CFLAGS := -O1 -g -Wall -Wextra -Wno-unused-parameter -I. -I$(L) -I$(S) -I$(TOP)/rdmany/sys/linux/uapi -pthread

$(OUT)/test_linkcore: test_linkcore.c $(L)/linkcore.c $(S)/hw_soft.c $(L)/linkcore.h $(S)/hw_soft.h kshim.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -o $@ test_linkcore.c $(L)/linkcore.c $(S)/hw_soft.c

check: $(OUT)/test_linkcore
	$(OUT)/test_linkcore

.PHONY: check
