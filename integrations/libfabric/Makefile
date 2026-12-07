# SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
#
# The libfabric provider `rdmany`, built out of libfabric's tree as an
# external plug-in (librdmany-fi.so, loaded through FI_PROVIDER_PATH).
#
#   make LIBFABRIC_SRC=<release source> LIBFABRIC_BUILD=<its configured build dir> [TESTING=1 OUT=<dir>]
#
# Like libfabric's own plug-ins, it compiles libfabric's shared sources
# (`common_srcs` of the release's Makefile.am: the util code) into the plug-in,
# against that release's config.h; nothing of libfabric is kept in this tree.
# fetch.sh downloads the release named in upstream.conf, checks it and
# configures it. The plug-in must be loaded by a libfabric at least as new as
# the release it was built against (it refuses an older one at load).
#
# Linux and macOS. Nothing is installed.

TOP := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
LIBFABRIC_SRC ?=
LIBFABRIC_BUILD ?=
# the verbs header: the engine's own copy (rdma-core's layouts) by default; on a Mac, the ported
# library's headers: VERBS_CPPFLAGS="-I<tree>/include -I<tree>/compat/darwin"
VERBS_INC ?= $(TOP)/rdmany/include
VERBS_CPPFLAGS ?= -I$(VERBS_INC)
# the connection manager's HMAC (rcm_hmac.h, header only), used unchanged by the set-up's cable proof
RCM_INC ?= $(TOP)/rdmany/cm
OUT ?= $(TOP)/build/libfabric-provider

ifeq ($(LIBFABRIC_SRC),)
$(error give LIBFABRIC_SRC (a libfabric release source tree) and LIBFABRIC_BUILD (its configured build directory); see fetch.sh)
endif
ifeq ($(LIBFABRIC_BUILD),)
$(error give LIBFABRIC_BUILD, the directory where that release was configured)
endif

UNAME := $(shell uname -s)
CC ?= cc
CFLAGS ?= -O2 -g
LF_CPPFLAGS := -I$(LIBFABRIC_BUILD) -I$(LIBFABRIC_SRC)/include \
	-D_GNU_SOURCE -D__USE_XOPEN2K8 -DSYSCONFDIR=\"/etc\" -DRDMADIR=\"/etc/rdma\" \
	-DPROVDLDIR=\"/nonexistent\"
# libfabric's headers as system headers for our own files: their warnings are not ours
PROV_CPPFLAGS := $(subst -I$(LIBFABRIC_SRC)/include,-isystem $(LIBFABRIC_SRC)/include,$(LF_CPPFLAGS))
PROV_CFLAGS := $(CFLAGS) -std=gnu11 -fPIC -fvisibility=hidden -pthread -Wall -Wextra \
	-Wno-unused-parameter -Wno-missing-field-initializers
# TESTING=1: a testing build (RDFI_TESTING), whose test-only switches the tests read
# (FI_RDMANY_TEST_LINKFAIL_CANCELED); never one to use otherwise. Give it its own OUT.
ifeq ($(TESTING),1)
PROV_CFLAGS += -DRDFI_TESTING
endif
LF_CFLAGS := $(CFLAGS) -fPIC -fvisibility=hidden -pthread -w
LIBS := $(shell sed -n 's/^LIBS = //p' $(LIBFABRIC_BUILD)/Makefile)

# libfabric's shared sources, as the release lists them
COMMON_SRCS := $(shell awk '/^common_srcs =/{f=1;next} f&&/^$$/{exit} f{gsub(/\\/,"");print $$1}' \
	$(LIBFABRIC_SRC)/Makefile.am | grep '\.c$$')
ifeq ($(UNAME),Darwin)
COMMON_SRCS += src/osx/osd.c src/unix/osd.c
SHFLAGS := -dynamiclib -undefined dynamic_lookup
else
COMMON_SRCS += src/unix/osd.c src/linux/osd.c
ifneq ($(shell grep -c 'define HAVE_LINUX_PERF_RDPMC 1' $(LIBFABRIC_BUILD)/config.h),0)
COMMON_SRCS += src/linux/rdpmc.c
endif
ifneq ($(shell grep -c 'define HAVE_LIBURING 1' $(LIBFABRIC_BUILD)/config.h),0)
COMMON_SRCS += src/iouring.c
LIBS += -luring
endif
SHFLAGS := -shared -Wl,-soname,librdmany-fi.so
endif

PROV_SRCS := $(wildcard $(TOP)/integrations/libfabric/prov/rdmany/src/*.c)
PROV_HDRS := $(wildcard $(TOP)/integrations/libfabric/prov/rdmany/src/*.h) $(RCM_INC)/rcm_hmac.h
PROV_OBJS := $(patsubst $(TOP)/integrations/libfabric/prov/rdmany/src/%.c,$(OUT)/obj/prov/%.o,$(PROV_SRCS))
LF_OBJS := $(patsubst %.c,$(OUT)/obj/libfabric/%.o,$(COMMON_SRCS))
MUXD_SRC := $(TOP)/integrations/libfabric/prov/rdmany/muxd/rdmany_muxd.c
MUXD_CFLAGS := $(CFLAGS) -std=gnu11 -pthread -Wall -Wextra \
	-Wno-unused-parameter -Wno-missing-field-initializers
ifeq ($(UNAME),Darwin)
MUXD_LIBS :=
else
MUXD_LIBS := -ldl -lrt
endif

.PHONY: all clean print-common
all: $(OUT)/librdmany-fi.so $(OUT)/rdmany-muxd

$(OUT)/obj/prov/%.o: $(TOP)/integrations/libfabric/prov/rdmany/src/%.c $(PROV_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(PROV_CFLAGS) $(PROV_CPPFLAGS) $(VERBS_CPPFLAGS) -I$(RCM_INC) -c $< -o $@

$(OUT)/obj/libfabric/%.o: $(LIBFABRIC_SRC)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(LF_CFLAGS) $(LF_CPPFLAGS) -c $< -o $@

# fi_* entry points stay undefined: they bind to the libfabric that loads the plug-in
$(OUT)/librdmany-fi.so: $(PROV_OBJS) $(LF_OBJS)
	$(CC) $(SHFLAGS) -pthread -o $@ $^ $(LIBS)

$(OUT)/rdmany-muxd: $(MUXD_SRC) $(TOP)/integrations/libfabric/prov/rdmany/src/rdmany_mux.h
	@mkdir -p $(dir $@)
	$(CC) $(MUXD_CFLAGS) -isystem $(LIBFABRIC_SRC)/include -I$(LIBFABRIC_BUILD) \
		-I$(TOP)/integrations/libfabric/prov/rdmany/src -D_GNU_SOURCE \
		-o $@ $(MUXD_SRC) $(MUXD_LIBS)

print-common:
	@echo $(COMMON_SRCS)

clean:
	rm -rf $(OUT)
