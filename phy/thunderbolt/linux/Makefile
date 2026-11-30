# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# The user-space Thunderbolt link on Linux (user/tb_link_linux.c), tested without hardware.
#
#   make          a copy of the engine whose cable back end ("sim" in this build) runs over
#                 user/tb_link_linux.c instead of the simulated link, with the engine's tests and
#                 benchmark linked against it
#   make check    those tests on the link's emulation of the kernel interface and of two
#                 controllers (RDMANY_TB_EMU=1), in the three doorbell modes. No hardware, no
#                 kernel module (tests/phy/thunderbolt/linux/run.sh). Then make races.
#   make races    tests/phy/thunderbolt/linux/test_armed.c (the device path's armed flag between
#                 two threads) under ThreadSanitizer, with halt_on_error
#
# Everything goes under build/thunderbolt-linux/ at the top of the repository.
TOP := ../../..
CC ?= cc
OUT ?= $(TOP)/build/thunderbolt-linux
INC := $(TOP)/rdmany/include
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -fPIC -I$(INC) -Iuser -I$(TOP)/rdmany/sys/linux/uapi -pthread
LDLIBS += -pthread

SRCS := transport.c verbs_front.c backend_sim.c rxpool.c backend_link.c tb_link_linux.c link_route.c link_sim.c link_stripe.c
OBJS := $(patsubst %.c,$(OUT)/obj/%.o,$(SRCS))
HDRS := $(wildcard $(INC)/rdmany/*.h $(INC)/infiniband/*.h user/*.h)
vpath %.c $(TOP)/rdmany/engine $(TOP)/phy/sim user

.PHONY: all check races clean
all: $(OUT)/librdmany-engine.a $(OUT)/rdmany_perf $(OUT)/test_verbs $(OUT)/test_armed

# the cable back end of this build takes its link driver from tb_link_linux.c
$(OUT)/obj/backend_link.o: CFLAGS += -Drdmany_link_sim=rdmany_link_tb_linux
# and so do its lanes ("sim-lanes" in this build: several emulated ring pairs as one link)
$(OUT)/obj/link_stripe.o: CFLAGS += -Drdmany_link_sim=rdmany_link_tb_linux

$(OUT)/obj/%.o: %.c $(HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/librdmany-engine.a: $(OBJS)
	$(AR) rcs $@ $^

$(OUT)/rdmany_perf: $(TOP)/tools/diag/rdmany_perf.c $(OUT)/librdmany-engine.a $(HDRS)
	$(CC) $(CFLAGS) $< $(OUT)/librdmany-engine.a -o $@ $(LDLIBS) -lm

$(OUT)/test_verbs: $(TOP)/tests/rdmany/engine/test_verbs.c $(OUT)/librdmany-engine.a $(HDRS)
	$(CC) $(CFLAGS) $< $(OUT)/librdmany-engine.a -o $@ $(LDLIBS)

# the device path's armed flag between two threads: user/tb_link_linux.c included whole, with RDMANY_TB_RC
ARMED := $(TOP)/tests/phy/thunderbolt/linux/test_armed.c
ARMED_DEPS := $(ARMED) user/tb_link_linux.c $(HDRS) $(wildcard $(TOP)/rdmany/sys/linux/uapi/*.h)
$(OUT)/test_armed: $(ARMED_DEPS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DRDMANY_TB_RC $< -o $@ $(LDLIBS)
$(OUT)/test_armed_tsan: $(ARMED_DEPS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -O1 -g -fno-omit-frame-pointer -fsanitize=thread -DRDMANY_TB_RC $< -o $@ $(LDLIBS)

check: all
	sh $(TOP)/tests/phy/thunderbolt/linux/run.sh $(OUT)
	$(MAKE) races

races: $(OUT)/test_armed_tsan
	TSAN_OPTIONS="halt_on_error=1 exitcode=66" $(OUT)/test_armed_tsan

clean:
	rm -rf $(OUT)
