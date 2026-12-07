# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
# Tests of the provider glue's parts that need no rdma-core (rdmany/verbs/rdmany_links.h, rdmany_join.h,
# rdmany_names.h, rdmany_bridge.h, rdmany_maclink.h).
#
#   make check    build and run them: the link table plain and under the thread sanitizer, the choice between
#                 separate and joined links plain and under AddressSanitizer with UBSan (its lines are cut to fit),
#                 the device names given in the environment (RDMANY_DEVICE_NAMES, and the line of an entry of
#                 RDMANY_DESIGNATED that names a device not listed) the same way, the judgement of
#                 macOS's Thunderbolt Bridge and its line, plain and under the same sanitizers, and which link
#                 carries each cable of a Mac (RDMANY_MAC_LINK); and the Mac tool device-names.sh on captured
#                 outputs of three Macs and broken ones (POSIX sh and awk: no Mac needed)
#
# Everything goes under ../../../build/rdmany-glue-tests.
CC ?= cc
OUT := ../../../build/rdmany-glue-tests
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -pthread -I../../../rdmany/verbs -I../../../rdmany/sys/macos -I../../../rdmany/include
HDRS := ../../../rdmany/verbs/rdmany_links.h ../../../rdmany/include/rdmany_join.h ../../../rdmany/sys/macos/rdmany_names.h \
	../../../rdmany/sys/macos/rdmany_bridge.h ../../../rdmany/sys/macos/rdmany_maclink.h

.PHONY: all check clean
all: $(OUT)/test_links $(OUT)/test_links_tsan $(OUT)/test_join $(OUT)/test_join_asan $(OUT)/test_names \
	$(OUT)/test_names_asan $(OUT)/test_bridge $(OUT)/test_bridge_asan $(OUT)/test_maclink $(OUT)/test_maclink_asan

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

$(OUT)/test_names: test_names.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/test_names_asan: test_names.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(OUT)/test_bridge: test_bridge.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/test_bridge_asan: test_bridge.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

$(OUT)/test_maclink: test_maclink.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $< -o $@

$(OUT)/test_maclink_asan: test_maclink.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all $< -o $@

# A program opens only the transport it uses: the macOS seam must not reach for the meeting of the link over a
# device's own RDMA on behalf of a cable that runs on our extension's rings (it did until 2026-12-01: a datagram
# socket on the cable's IP interface and a thread, in every program on a Thunderbolt 5 Mac). The seam builds only on
# a Mac and that path needs the extension and a cable, so this is checked in its source, here, on every system.
.PHONY: check-seam
check-seam:
	@if grep -n 'rdmany_link_uc_other\|rings_say' ../../../rdmany/sys/macos/provider_macos.c; then \
		echo "FAIL: the macOS seam (provider_macos.c) opens the rings' end of the device link's meeting: a cable on our extension's rings must open nothing beyond its rings"; \
		exit 1; \
	else echo "seam: a cable on the rings opens nothing beyond its rings (no call of rdmany_link_uc_other_*)"; fi

# The release's plain Mac build carries only our extension's link (RDMANY_APPLE_LINK not defined): check both the
# macOS seam's source (seam-plain.awk, with its -v on=1 must-fail) and an archive of the portable engine objects from
# rdma-core/macos/build-provider.sh --engine-lists (check-no-apple-link.sh, with the Apple-enabled objects as must-fail).
.PHONY: check-seam-plain check-no-apple-link
check-seam-plain: seam-plain.awk ../../../rdmany/sys/macos/provider_macos.c
	@awk -f seam-plain.awk ../../../rdmany/sys/macos/provider_macos.c
	@echo "seam-plain: provider_macos.c without RDMANY_APPLE_LINK names nothing of Apple's link"
	@if awk -f seam-plain.awk -v on=1 ../../../rdmany/sys/macos/provider_macos.c > /dev/null; then \
		echo "FAIL: seam-plain.awk -v on=1 passed: its must-fail did not catch Apple's link"; \
		exit 1; \
	else echo "seam-plain must-fail: ok (with RDMANY_APPLE_LINK on, seam-plain.awk catches Apple's link)"; fi

check-no-apple-link: check-no-apple-link.sh ../../../rdma-core/macos/build-provider.sh
	@set -eu; \
	mkdir -p $(OUT)/engine-plain $(OUT)/engine-apple; \
	rm -f $(OUT)/engine-plain/*.o $(OUT)/engine-plain/engine_plain.a $(OUT)/engine-apple/*.o $(OUT)/engine-apple/engine_apple.a; \
	lists=$$(sh ../../../rdma-core/macos/build-provider.sh --engine-lists); \
	plain=$$(printf '%s\n' "$$lists" | sed -n 's/^plain: //p'); \
	apple=$$(printf '%s\n' "$$lists" | sed -n 's/^apple: //p'); \
	maconly=$$(printf '%s\n' "$$lists" | sed -n 's/^mac-only: //p'); \
	adefs=$$(printf '%s\n' "$$lists" | sed -n 's/^apple-defs: //p'); \
	pobjs=""; \
	for s in $$plain; do \
		case " $$maconly " in *" $$s "*) continue;; esac; \
		b=$$(basename "$$s"); \
		$(CC) -O2 -std=gnu11 -Wall -Wextra -I../../../rdmany/include -I../../../rdmany/cm -c ../../../$$s.c -o $(OUT)/engine-plain/$$b.o; \
		pobjs="$$pobjs $(OUT)/engine-plain/$$b.o"; \
	done; \
	ar rcs $(OUT)/engine-plain/engine_plain.a $$pobjs; \
	sh check-no-apple-link.sh $(OUT)/engine-plain/engine_plain.a; \
	aobjs=""; \
	for s in $$apple; do \
		case " $$maconly " in *" $$s "*) continue;; esac; \
		b=$$(basename "$$s"); \
		$(CC) -O2 -std=gnu11 -Wall -Wextra $$adefs -I../../../rdmany/include -I../../../rdmany/cm -c ../../../$$s.c -o $(OUT)/engine-apple/$$b.o; \
		aobjs="$$aobjs $(OUT)/engine-apple/$$b.o"; \
	done; \
	$(CC) -O2 -std=gnu11 -Wall -Wextra $$adefs -I../../../rdmany/include -I../../../rdmany/cm -c ../../../rdmany/engine/backend_link.c -o $(OUT)/engine-apple/backend_link.o; \
	aobjs="$$aobjs $(OUT)/engine-apple/backend_link.o"; \
	ar rcs $(OUT)/engine-apple/engine_apple.a $$aobjs; \
	rc=0; out=$$(sh check-no-apple-link.sh $(OUT)/engine-apple/engine_apple.a 2>&1) || rc=$$?; \
	if [ "$$rc" = 1 ] && printf '%s\n' "$$out" | grep -q "holds code of the link over Apple's own RDMA"; then \
		echo "check-no-apple-link must-fail: ok (Apple-enabled engine archive caught: $$out)"; \
	else \
		echo "FAIL: check-no-apple-link must-fail did not catch Apple-enabled engine archive (rc=$$rc): $$out"; \
		exit 1; \
	fi

# Which Thunderbolt port is which device on a Mac (the tool device-names.sh): its test reads captures of
# system_profiler and networksetup, under every sh and awk it finds, on any system.
DEVNAMES_TEST := ../../tools/macos/device-names/run.sh
DEVNAMES_TOOL := ../../../tools/macos/device-names.sh

.PHONY: check-device-names
check-device-names:
	sh $(DEVNAMES_TEST) $(DEVNAMES_TOOL)

check: all check-seam check-seam-plain check-no-apple-link check-device-names
	$(OUT)/test_links
	TSAN_OPTIONS=halt_on_error=1:exitcode=66 $(OUT)/test_links_tsan
	$(OUT)/test_join
	$(OUT)/test_join_asan
	$(OUT)/test_names
	$(OUT)/test_names_asan
	$(OUT)/test_bridge
	$(OUT)/test_bridge_asan
	$(OUT)/test_maclink
	$(OUT)/test_maclink_asan

clean:
	rm -rf $(OUT)
