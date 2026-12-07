# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# The engine's decode exchange over the verbs API, without a GPU: built against the system's libibverbs
# (libibverbs-dev). It runs between two hosts, or on one host over the module's software cable (README.md);
# it needs the module loaded, so it is not part of the tree's make check.
CC ?= cc
OUT ?= ../../build/integrations-check

all: $(OUT)/fastreduce-check
$(OUT)/fastreduce-check: fastreduce-check.c
	@mkdir -p $(OUT)
	$(CC) -O2 -pthread -o $@ $< -libverbs

clean:
	rm -rf $(OUT)

.PHONY: all clean
