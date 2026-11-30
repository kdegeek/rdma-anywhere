# SPDX-License-Identifier: GPL-2.0-only
# rdmany_tb kernel module, built out of tree and out of the source directories.
#
#   make                      against the running kernel (/lib/modules/$(uname -r)/build)
#   make KDIR=<prepared tree> against another kernel
#   make KARGS="CC=cc ..."    extra arguments for the kernel's make
#
# The sources of the four directories are copied to $(OUT) and built there, so that the
# source tree stays clean. Nothing is installed and nothing is loaded.
TOP := $(abspath ../../../..)
KDIR ?= /lib/modules/$(shell uname -r)/build
KREL ?= $(if $(filter /lib/modules/%/build,$(KDIR)),$(notdir $(patsubst %/build,%,$(KDIR))),$(shell $(MAKE) -s -C $(KDIR) kernelrelease 2>/dev/null))
OUT ?= $(TOP)/build/rdmany_tb/$(KREL)
DEV := $(TOP)/rdmany/sys/linux/kernel
SRCS := $(DEV)/main.c $(DEV)/ibdev.c $(DEV)/rdmany_kernel.h $(DEV)/Kbuild \
	$(TOP)/rdmany/linkcore/linkcore.c $(TOP)/rdmany/linkcore/linkcore.h \
	$(TOP)/rdmany/sys/linux/uapi/rdmany-abi.h \
	$(TOP)/phy/thunderbolt/linux/kernel/hw_tb.c \
	$(TOP)/phy/soft/linux/hw_soft.c $(TOP)/phy/soft/linux/hw_soft.h

.PHONY: all clean
all:
	@mkdir -p $(OUT)
	cp $(SRCS) $(OUT)/
	$(MAKE) -C $(KDIR) M=$(OUT) $(KARGS) modules
	@echo "built $(OUT)/rdmany_tb.ko (not installed, not loaded)"

clean:
	rm -rf $(OUT)
