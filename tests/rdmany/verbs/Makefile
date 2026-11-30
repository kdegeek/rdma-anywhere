# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# Tests of the provider glue's parts that need no rdma-core (rdmany/verbs/rdmany_links.h, rdmany_join.h).
#
#   make check    build and run them: the link table plain and under the thread sanitizer, the choice between
#                 separate and joined links plain and under AddressSanitizer with UBSan (its lines are cut to fit)
#
# Everything goes under ../../../build/rdmany-glue-tests.
CC ?= cc
OUT := ../../../build/rdmany-glue-tests
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -pthread -I../../../rdmany/verbs -I../../../rdmany/include
HDRS := ../../../rdmany/verbs/rdmany_links.h ../../../rdmany/include/rdmany_join.h

.PHONY: all check clean
all: $(OUT)/test_links $(OUT)/test_links_tsan $(OUT)/test_join $(OUT)/test_join_asan

$(OUT)/test_links: test_links.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/test_links_tsan: test_links.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -fno-omit-frame-pointer -fsanitize=thread $< -o $@

$(OUT)/test_join: test_join.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/test_join_asan: test_join.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

check: all
	$(OUT)/test_links
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 $(OUT)/test_links_tsan
	$(OUT)/test_join
	$(OUT)/test_join_asan

clean:
	rm -rf $(OUT)
