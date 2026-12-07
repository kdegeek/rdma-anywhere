# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
#
# rdma-core's libibverbs on macOS (arm64, Apple clang), built from the tree
# that rdma-core/macos/import.py makes; this file is that tree's
# Makefile. GNU Make 3.81 (what macOS has), clang; no cmake, no pkg-config.
#
#   make lib            build/lib/libibverbs-rdma-anywhere.1.dylib
#   make testlib        the same with the test provider tests/darwin/loop.c
#                       linked in: build/lib/libibverbs-rdma-anywhere-test.1.dylib
#   make examples       ibv_devices, ibv_devinfo, ibv_uc_pingpong,
#                       ibv_rc_pingpong, ibv_asyncwatch in build/bin/, from
#                       upstream's sources unchanged, linked with $(VERBSLIB)
#   make tests          every tests/darwin/test_*.c into build/tests/, linked
#                       with the test library
#   make check          run the tests, then ibv_devices and ibv_devinfo -v
#                       linked with the test library
#   make install        the library, the public headers, the examples, an
#                       empty configuration folder and a pkg-config file
#                       under $(DESTDIR)$(PREFIX), as laid out below
#   make print-changed  statistics of the patches to upstream's files
#   make clean
#
# Variables that may be set on the command line:
#   CC              the compiler (clang)
#   NICE            prefixed to every compile and link (nice -n 19)
#   WERROR          -Werror to turn warnings into errors (empty: they are not)
#   PREFIX          installation prefix (/usr/local): compiled into config.h
#                   (the configuration folder) and where make install puts
#                   everything; give the same at the build and at install
#   DESTDIR         put before every path make install writes, and in none
#                   of the files it writes (empty)
#   PROVIDER_SRCS   extra sources compiled into the library: a provider
#                   linked in, which registers itself from its constructor
#   PROVIDER_EXPORTS  files of extra symbols to export from the library
#   PROVIDER_OBJS_EXTRA  objects made elsewhere and linked into the library
#                   after the others: a provider built by its own script
#   PROVIDER_LDLIBS appended to the library's link line (what such a provider
#                   needs: frameworks, libraries)
#   VERBSLIB        the library the examples are linked with (the plain one)
#   CPPFLAGS, CFLAGS, LDFLAGS  appended to the compile and link lines
#
# What make install puts under $(PREFIX):
#   lib/rdma-anywhere/libibverbs-rdma-anywhere.1.dylib, and its development
#                   link libibverbs-rdma-anywhere.dylib: a folder of its own,
#                   so that it never stands beside another verbs library
#   include/infiniband/  the public headers upstream installs
#                   (publish_headers(infiniband ...))
#   include/rdma/   the kernel interface headers those include, which Linux
#                   has from its kernel: ib_user_verbs.h, ib_user_sa.h
#   include/rdma-anywhere/compat/  the stand-ins those need on a Mac:
#                   linux/types.h, linux/if_ether.h, endian.h
#   bin/            the five examples of make examples
#   etc/rdma-anywhere/libibverbs.d/  the provider loader's configuration
#                   folder (IBV_CONFIG_DIR, config.h), created empty
#   lib/pkgconfig/libibverbs-rdma-anywhere.pc  compat/ then include/ on the
#                   include path, the library, and a run path to it
# The library's install name stays @rpath/libibverbs-rdma-anywhere.1.dylib,
# as in the build tree, so nothing is rewritten or signed again at install: a
# program finds the library through a run path of its own. The examples carry
# @loader_path/../lib/rdma-anywhere, which from bin/ is the installed
# library; the .pc file gives a program -Wl,-rpath to that folder. make
# install takes the library and the examples as built: give it the variables
# the build had.

CC = clang
AR = ar
NICE = nice -n 19
WERROR =
PREFIX = /usr/local
DESTDIR =
INSTALL = install
PROVIDER_SRCS =
PROVIDER_EXPORTS =
PROVIDER_OBJS_EXTRA =
PROVIDER_LDLIBS =

LIBNAME = libibverbs-rdma-anywhere
LIB = build/lib/$(LIBNAME).1.dylib
LIB_LINK = build/lib/$(LIBNAME).dylib
TESTLIB = build/lib/$(LIBNAME)-test.1.dylib
TESTLIB_LINK = build/lib/$(LIBNAME)-test.dylib
VERBSLIB = $(LIB)

# upstream: rdma_library(ibverbs ... 1 1.15.${PACKAGE_VERSION}); Mach-O takes
# at most three numbers. Upstream's pkg-config file carries the same.
LIB_CURRENT = 1.15.61
LIB_VERSION = -compatibility_version 1 -current_version $(LIB_CURRENT)
EXPORTS = libibverbs/libibverbs.exports

# What upstream's root CMakeLists.txt gives: C11 with GNU extensions
# (CMAKE_C_STANDARD 11), RelWithDebInfo (-O2 -g, NDEBUG not defined,
# VERBS_DEBUG defined), and the warnings it adds with RDMA_AddOptCFlag that
# Apple clang 15 has (-Wno-gnu-variable-sized-type-not-at-end is what it adds
# for clang; -Wcast-align=strict, gcc's, is left out).
CSTD = -std=gnu11
OPTFLAGS = -O2 -g
WARNINGS = -Wall -Wextra -Wno-sign-compare -Wno-unused-parameter \
	-Wmissing-prototypes -Wmissing-declarations -Wwrite-strings \
	-Wformat=2 -Wcast-function-type -Wformat-nonliteral -Wdate-time \
	-Wnested-externs -Wshadow -Wno-gnu-variable-sized-type-not-at-end \
	-Wstrict-prototypes -Wold-style-definition -Wredundant-decls

# Apple clang 21 warns of three classes in upstream's own files (buffers
# folded to constant arrays, cmd.c's const pointers to unset data, device.c's
# casts): they are off for upstream's sources only (UPSTREAM_OBJS), each flag
# given only if $(CC) knows it (clang 15 lacks some), as RDMA_AddOptCFlag.
cc-option = $(shell $(CC) -Werror $(1) -x c -fsyntax-only /dev/null \
	>/dev/null 2>&1 && echo $(1))
UPSTREAM_NOWARN := $(call cc-option,-Wno-gnu-folding-constant) \
	$(call cc-option,-Wno-uninitialized-const-pointer) \
	$(call cc-option,-Wno-cast-function-type-strict)
OBJ_NOWARN =

# Our stand-ins first, then the published headers, then the tree's root.
INCLUDES = -Icompat/darwin -Iinclude -I.
DEFINES = -DVERBS_DEBUG -DRDMANY_PREFIX='"$(PREFIX)"'

ALL_CPPFLAGS = $(INCLUDES) $(DEFINES) $(CPPFLAGS)
ALL_CFLAGS = $(CSTD) $(OPTFLAGS) -fPIC $(WARNINGS) $(OBJ_NOWARN) $(WERROR) \
	$(CFLAGS)

OBJDIR = build/obj
obj = $(patsubst %.c,$(OBJDIR)/%.o,$(1))

# upstream's libibverbs/CMakeLists.txt, less compat-1_0.c, and less
# ibdev_nl.c, memory.c, neigh.c and sysfs.c, which libibverbs/darwin/
# replaces.
LIBIBVERBS_SRCS = \
	libibverbs/all_providers.c \
	libibverbs/cmd.c \
	libibverbs/cmd_ah.c \
	libibverbs/cmd_counters.c \
	libibverbs/cmd_cq.c \
	libibverbs/cmd_device.c \
	libibverbs/cmd_dm.c \
	libibverbs/cmd_dmah.c \
	libibverbs/cmd_fallback.c \
	libibverbs/cmd_flow.c \
	libibverbs/cmd_flow_action.c \
	libibverbs/cmd_ioctl.c \
	libibverbs/cmd_mr.c \
	libibverbs/cmd_mw.c \
	libibverbs/cmd_pd.c \
	libibverbs/cmd_qp.c \
	libibverbs/cmd_rwq_ind.c \
	libibverbs/cmd_srq.c \
	libibverbs/cmd_wq.c \
	libibverbs/cmd_xrcd.c \
	libibverbs/device.c \
	libibverbs/dummy_ops.c \
	libibverbs/dynamic_driver.c \
	libibverbs/enum_strs.c \
	libibverbs/init.c \
	libibverbs/marshall.c \
	libibverbs/static_driver.c \
	libibverbs/verbs.c
DARWIN_SRCS = $(sort $(wildcard libibverbs/darwin/*.c))
# upstream links ccan and rdma_util (COMMON_LIBS) into every library and
# program; of util/ only util.c is taken.
UTIL_SRCS = util/util.c
CCAN_SRCS = ccan/ilog.c ccan/list.c ccan/str.c
LIB_SRCS = $(LIBIBVERBS_SRCS) $(DARWIN_SRCS) $(UTIL_SRCS) $(CCAN_SRCS)

LIB_OBJS = $(call obj,$(LIB_SRCS))
PROVIDER_OBJS = $(call obj,$(PROVIDER_SRCS))
COMMON_LIBS = build/lib/libccan.a build/lib/librdma_util.a

TEST_PROVIDER_SRCS = tests/darwin/loop.c
TEST_PROVIDER_OBJS = $(call obj,$(TEST_PROVIDER_SRCS))
# Symbols of the test provider that tests call, if it has any.
TEST_EXPORTS = $(wildcard tests/darwin/loop.exports)
TEST_SRCS = $(sort $(wildcard tests/darwin/test_*.c))
# layout_dump.c is a program of its own, compiled by hand against each copy
# of infiniband/verbs.h it compares; any other .c of tests/darwin/ is a
# helper linked into every test.
TEST_STANDALONE_SRCS = tests/darwin/layout_dump.c
TEST_HELPER_SRCS = $(filter-out $(TEST_PROVIDER_SRCS) $(TEST_SRCS) \
	$(TEST_STANDALONE_SRCS),$(sort $(wildcard tests/darwin/*.c)))
TESTS = $(patsubst tests/darwin/%.c,build/tests/%,$(TEST_SRCS))

# upstream's libibverbs/examples/CMakeLists.txt: the ping-pongs also link
# pingpong.c (ibverbs_tools).
EXAMPLE_DIR = libibverbs/examples
PINGPONG_OBJS = $(call obj,$(EXAMPLE_DIR)/pingpong.c)
EXAMPLES = build/bin/ibv_devices build/bin/ibv_devinfo \
	build/bin/ibv_uc_pingpong build/bin/ibv_rc_pingpong \
	build/bin/ibv_asyncwatch
CHECK_EXAMPLES = build/tests/ibv_devices build/tests/ibv_devinfo

EXAMPLE_SRCS = $(EXAMPLE_DIR)/device_list.c $(EXAMPLE_DIR)/devinfo.c \
	$(EXAMPLE_DIR)/uc_pingpong.c $(EXAMPLE_DIR)/rc_pingpong.c \
	$(EXAMPLE_DIR)/asyncwatch.c $(EXAMPLE_DIR)/pingpong.c
ALL_OBJS = $(LIB_OBJS) $(PROVIDER_OBJS) $(TEST_PROVIDER_OBJS) \
	$(call obj,$(EXAMPLE_SRCS) $(TEST_SRCS) $(TEST_HELPER_SRCS))

# Upstream's own objects, compiled with UPSTREAM_NOWARN; libibverbs/darwin/,
# the providers and the tests are not among them.
UPSTREAM_OBJS = $(call obj,$(LIBIBVERBS_SRCS) $(UTIL_SRCS) $(CCAN_SRCS) \
	$(EXAMPLE_SRCS))
$(UPSTREAM_OBJS): OBJ_NOWARN = $(UPSTREAM_NOWARN)

# Programs find the library through an rpath to build/lib, and to the
# directory of $(VERBSLIB) when it lies elsewhere. The examples carry one
# more, first: ../lib/rdma-anywhere, where make install puts the library
# beside bin/ (the build tree has no such folder: dyld tries the next one).
comma := ,
INST_LIBSUBDIR = lib/rdma-anywhere
RPATH_BUILD = -Wl,-rpath,@loader_path/../lib
RPATH_INSTALL = -Wl,-rpath,@loader_path/../$(INST_LIBSUBDIR)
VERBSLIB_RPATH = $(if $(filter build/lib/%,$(VERBSLIB)),,\
	-Wl$(comma)-rpath$(comma)$(dir $(abspath $(VERBSLIB))))
LINK_RPATH = $(RPATH_BUILD)
$(EXAMPLES): LINK_RPATH = $(RPATH_INSTALL) $(RPATH_BUILD) $(VERBSLIB_RPATH)

# make install: the layout is described at the head of this file.
INST_LIBDIR = $(PREFIX)/$(INST_LIBSUBDIR)
INST_INCDIR = $(PREFIX)/include
INST_COMPATSUBDIR = rdma-anywhere/compat
INST_COMPATDIR = $(INST_INCDIR)/$(INST_COMPATSUBDIR)
INST_BINDIR = $(PREFIX)/bin
INST_CONFDIR = $(PREFIX)/etc/rdma-anywhere/libibverbs.d
INST_PCDIR = $(PREFIX)/lib/pkgconfig
INST_DIRS = $(INST_LIBDIR) $(INST_INCDIR)/infiniband $(INST_INCDIR)/rdma \
	$(INST_COMPATDIR)/linux $(INST_BINDIR) $(INST_CONFDIR) $(INST_PCDIR)
# upstream's publish_headers(infiniband ...) of libibverbs/ and
# kernel-headers/, the headers it installs; then the kernel's headers they
# include: <rdma/ib_user_verbs.h> (ib_user_ioctl_verbs.h) and
# <rdma/ib_user_sa.h> (sa-kern-abi.h), which include only <linux/types.h>.
PUBLIC_HEADERS = libibverbs/arch.h libibverbs/opcode.h \
	libibverbs/sa-kern-abi.h libibverbs/sa.h libibverbs/verbs.h \
	libibverbs/verbs_api.h libibverbs/tm_types.h \
	kernel-headers/rdma/ib_user_ioctl_verbs.h
KERNEL_HEADERS = kernel-headers/rdma/ib_user_verbs.h \
	kernel-headers/rdma/ib_user_sa.h
# The stand-ins of compat/darwin/ that those headers need, found by following
# their includes: linux/types.h (verbs.h, sa.h, tm_types.h and the kernel's
# headers), linux/if_ether.h (verbs.h), endian.h (arch.h). The others serve
# the build of the library and of the examples only.
COMPAT_HEADERS = linux/types.h linux/if_ether.h endian.h
# The pkg-config file; $$ leaves pkg-config's own ${...} to it. The run path
# is there because the library's install name is @rpath/...
PC = build/lib/pkgconfig/$(LIBNAME).pc
PC_LIBS = -L$${libdir} -l$(patsubst lib%,%,$(LIBNAME)) -Wl,-rpath,$${libdir}

PATCHES = $(sort $(wildcard patches/*.patch))

# $(PC) is phony so that each make install writes it from its own PREFIX.
.PHONY: all lib testlib examples tests check install not-testing $(PC) print-changed \
	clean
.DELETE_ON_ERROR:
# Keep the objects that pattern rules make on the way (the tests' objects).
.SECONDARY:
.SUFFIXES:

all: lib examples

lib: $(LIB) $(LIB_LINK)

testlib: $(TESTLIB) $(TESTLIB_LINK)

examples: $(EXAMPLES)

tests: $(TESTS)

$(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(NICE) $(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) -MMD -MP -c $< -o $@

# The objects, then the library (a .dylib), then the archives.
LINK_INPUTS = $(filter %.o,$^) $(filter-out %.o %.a,$^) $(filter %.a,$^)
define link-program
@mkdir -p $(dir $@)
$(NICE) $(CC) $(LDFLAGS) -o $@ $(LINK_INPUTS) $(LINK_RPATH)
endef

$(LIB): $(LIB_OBJS) $(PROVIDER_OBJS) $(PROVIDER_OBJS_EXTRA) $(EXPORTS) \
		$(PROVIDER_EXPORTS)
	@mkdir -p $(dir $@)
	cat $(EXPORTS) $(PROVIDER_EXPORTS) > build/lib/$(LIBNAME).exports
	$(NICE) $(CC) -dynamiclib -install_name @rpath/$(notdir $@) \
		$(LIB_VERSION) \
		-Wl,-exported_symbols_list,build/lib/$(LIBNAME).exports \
		$(LDFLAGS) -o $@ $(LIB_OBJS) $(PROVIDER_OBJS) \
		$(PROVIDER_OBJS_EXTRA) $(PROVIDER_LDLIBS)

$(LIB_LINK): $(LIB)
	ln -sf $(notdir $<) $@

$(TESTLIB): $(LIB_OBJS) $(TEST_PROVIDER_OBJS) $(EXPORTS) $(TEST_EXPORTS)
	@mkdir -p $(dir $@)
	cat $(EXPORTS) $(TEST_EXPORTS) > build/lib/$(LIBNAME)-test.exports
	$(NICE) $(CC) -dynamiclib -install_name @rpath/$(notdir $@) \
		$(LIB_VERSION) \
		-Wl,-exported_symbols_list,build/lib/$(LIBNAME)-test.exports \
		$(LDFLAGS) -o $@ $(LIB_OBJS) $(TEST_PROVIDER_OBJS)

$(TESTLIB_LINK): $(TESTLIB)
	ln -sf $(notdir $<) $@

build/lib/libccan.a: $(call obj,$(CCAN_SRCS))
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

build/lib/librdma_util.a: $(call obj,$(UTIL_SRCS))
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $^

build/bin/ibv_devices: $(call obj,$(EXAMPLE_DIR)/device_list.c) \
		$(VERBSLIB) $(COMMON_LIBS)
	$(link-program)

build/bin/ibv_devinfo: $(call obj,$(EXAMPLE_DIR)/devinfo.c) \
		$(VERBSLIB) $(COMMON_LIBS)
	$(link-program)

build/bin/ibv_uc_pingpong: $(call obj,$(EXAMPLE_DIR)/uc_pingpong.c) \
		$(PINGPONG_OBJS) $(VERBSLIB) $(COMMON_LIBS)
	$(link-program)

build/bin/ibv_rc_pingpong: $(call obj,$(EXAMPLE_DIR)/rc_pingpong.c) \
		$(PINGPONG_OBJS) $(VERBSLIB) $(COMMON_LIBS)
	$(link-program)

build/bin/ibv_asyncwatch: $(call obj,$(EXAMPLE_DIR)/asyncwatch.c) \
		$(VERBSLIB) $(COMMON_LIBS)
	$(link-program)

build/tests/ibv_devices: $(call obj,$(EXAMPLE_DIR)/device_list.c) \
		$(TESTLIB) $(COMMON_LIBS)
	$(link-program)

build/tests/ibv_devinfo: $(call obj,$(EXAMPLE_DIR)/devinfo.c) \
		$(TESTLIB) $(COMMON_LIBS)
	$(link-program)

build/tests/test_%: $(OBJDIR)/tests/darwin/test_%.o \
		$(call obj,$(TEST_HELPER_SRCS)) $(TESTLIB) $(COMMON_LIBS)
	$(link-program)

check: $(TESTS) $(CHECK_EXAMPLES)
	@set -e; for t in $(TESTS); do echo "== $$t"; $$t; done
	@echo "== build/tests/ibv_devices"; build/tests/ibv_devices
	@echo "== build/tests/ibv_devinfo -v"; build/tests/ibv_devinfo -v
	@echo "check: passed"

# A library linked with the engine's testing build (RDMANY_TESTING: test switches a plain build never reads) is never
# installed: its strings hold a name only that build's code reads (RDMANY_TEST_KEEP_FREED, rdmany/engine/transport.c),
# and the install stops with a line. NOT_TESTING_LIB names another file to judge (check-macos.sh step 12's must-fail).
# The target not-testing judges that file alone and builds nothing.
NOT_TESTING_LIB = $(LIB)
not-testing-check = @if LC_ALL=C grep -aq RDMANY_TEST_KEEP_FREED "$(1)"; then \
	echo "install: $(1) is a testing build (RDMANY_TESTING): never installed" >&2; exit 1; fi
not-testing:
	$(call not-testing-check,$(NOT_TESTING_LIB))

# install(1) puts a new file in place of the old one, never writes over it:
# macOS kills a signed program whose file changed under it.
install: lib examples $(PC)
	$(call not-testing-check,$(LIB))
	$(INSTALL) -d -m 755 $(addprefix $(DESTDIR),$(INST_DIRS))
	$(INSTALL) -m 755 $(LIB) $(DESTDIR)$(INST_LIBDIR)/
	ln -sf $(notdir $(LIB)) $(DESTDIR)$(INST_LIBDIR)/$(notdir $(LIB_LINK))
	$(INSTALL) -m 644 $(PUBLIC_HEADERS) $(DESTDIR)$(INST_INCDIR)/infiniband/
	$(INSTALL) -m 644 $(KERNEL_HEADERS) $(DESTDIR)$(INST_INCDIR)/rdma/
	for h in $(COMPAT_HEADERS); do \
		$(INSTALL) -m 644 compat/darwin/$$h \
			$(DESTDIR)$(INST_COMPATDIR)/$$h || exit 1; \
	done
	$(INSTALL) -m 755 $(EXAMPLES) $(DESTDIR)$(INST_BINDIR)/
	$(INSTALL) -m 644 $(PC) $(DESTDIR)$(INST_PCDIR)/

$(PC):
	@mkdir -p $(dir $@)
	printf '%s\n' 'prefix=$(PREFIX)' \
		'libdir=$${prefix}/$(INST_LIBSUBDIR)' \
		'includedir=$${prefix}/include' '' \
		'Name: $(LIBNAME)' \
		'Description: rdma-core libibverbs on macOS (rdma-anywhere)' \
		'Version: $(LIB_CURRENT)' \
		'Libs: $(PC_LIBS)' \
		'Cflags: -I$${includedir}/$(INST_COMPATSUBDIR) -I$${includedir}' \
		> $@

# Per file and in all: hunks, lines added, lines removed. Text before a
# patch's first "--- " line is its description and is not counted.
print-changed:
	@for p in $(PATCHES); do \
		awk ' \
		/^--- / { indiff = 1; next } \
		!indiff { next } \
		/^\+\+\+ / { f = substr($$2, 3); order[++n] = f; files++; next } \
		/^@@/ { h[f]++; hunks++; next } \
		/^\+/ { a[f]++; added++; next } \
		/^-/ { r[f]++; removed++; next } \
		END { \
			for (i = 1; i <= n; i++) \
				printf "  %-28s %d hunks, +%d -%d\n", order[i], \
					h[order[i]], a[order[i]], r[order[i]]; \
			printf "%s: %d files, %d hunks, %d lines added, %d removed\n", \
				FILENAME, files, hunks, added, removed; \
		}' "$$p"; \
	done

clean:
	rm -rf build

-include $(ALL_OBJS:.o=.d)
