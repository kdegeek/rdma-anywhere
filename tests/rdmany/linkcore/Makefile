# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# The link core (rdmany/linkcore/linkcore.c) in user space, over the software cable
# (phy/soft/linux/hw_soft.c) as a model of a controller, with kshim.h standing in for the few
# kernel services they use.
#   make check
TOP := ../../..
L := $(TOP)/rdmany/linkcore
S := $(TOP)/phy/soft/linux
OUT ?= $(TOP)/build/linkcore
D := $(TOP)/rdmany/sys/linux/kernel
CFLAGS := -O1 -g -Wall -Wextra -Wno-unused-parameter -I. -I$(L) -I$(S) -I$(D) -I$(TOP)/rdmany/sys/linux/uapi -pthread

# hands.c is the RDMA device's (what a lane's release hands on), compiled here so that the model runs its own code
$(OUT)/test_linkcore: test_linkcore.c $(L)/linkcore.c $(S)/hw_soft.c $(D)/hands.c $(L)/linkcore.h $(S)/hw_soft.h $(D)/hands.h kshim.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -o $@ test_linkcore.c $(L)/linkcore.c $(S)/hw_soft.c $(D)/hands.c

# the RDMA device names of the module's positions: main.c's lines between BEGIN rdmanyk_devname and
# END rdmanyk_devname, compiled as they stand with the testing build's switches (test_devname.c); and the run
# of test_devname that must fail, with the line it must fail with
DEVNAME_MUST_FAIL := the names follow the order of cabling
# the run of test_ids that must fail (the identifiers from the domain UUID again), and the line it must fail with
IDS_MUST_FAIL := is a function of the UUID
$(OUT)/devname_part.c: $(D)/main.c
	@mkdir -p $(OUT)
	sed -n '/BEGIN rdmanyk_devname/,/END rdmanyk_devname/p' $< > $@.tmp
	grep -q 'END rdmanyk_devname' $@.tmp && grep -q 'rdmanyk_devname_selftest' $@.tmp
	mv $@.tmp $@

$(OUT)/test_devname: test_devname.c $(OUT)/devname_part.c kshim.h
	$(CC) $(CFLAGS) -DRDMANY_TESTING -I$(OUT) -fsanitize=address,undefined -o $@ test_devname.c

# the identifiers' lines of main.c as they stand (BEGIN rdmanyk_ids to END rdmanyk_ids); both marks must be there
$(OUT)/ids_part.c: $(D)/main.c
	@mkdir -p $(OUT)
	sed -n '/BEGIN rdmanyk_ids/,/END rdmanyk_ids/p' $< > $@.tmp
	grep -q 'END rdmanyk_ids' $@.tmp && grep -q 'rdmanyk_ids_node_guid' $@.tmp
	mv $@.tmp $@

$(OUT)/test_ids: test_ids.c $(OUT)/devname_part.c $(OUT)/ids_part.c kshim.h
	$(CC) $(CFLAGS) -DRDMANY_TESTING -I$(OUT) -fsanitize=address,undefined -o $@ test_ids.c

check: $(OUT)/test_linkcore $(OUT)/test_devname $(OUT)/test_ids
	$(OUT)/test_linkcore
	$(OUT)/test_devname
	@out=$$($(OUT)/test_devname --by-order both-orders); st=$$?; printf '%s\n' "$$out"; \
	if [ $$st -eq 1 ] && printf '%s\n' "$$out" | grep -q '^FAIL both-orders: .*$(DEVNAME_MUST_FAIL)'; then \
		echo "test_devname --by-order both-orders failed as it must: $(DEVNAME_MUST_FAIL)"; \
	else \
		echo "test_devname --by-order both-orders did not fail with \"$(DEVNAME_MUST_FAIL)\" (exit $$st)"; exit 1; \
	fi
	$(OUT)/test_ids
	@out=$$($(OUT)/test_ids --by-uuid uuid); st=$$?; printf '%s\n' "$$out"; \
	if [ $$st -eq 1 ] && printf '%s\n' "$$out" | grep -q '^FAIL uuid: .*$(IDS_MUST_FAIL)'; then \
		echo "test_ids --by-uuid uuid failed as it must: $(IDS_MUST_FAIL)"; \
	else \
		echo "test_ids --by-uuid uuid did not fail with \"$(IDS_MUST_FAIL)\" (exit $$st)"; exit 1; \
	fi

.PHONY: check
