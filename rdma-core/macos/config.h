/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * config.h for macOS (arm64, Apple clang 15, Mach-O), written by hand.
 *
 * Upstream generates this file with CMake from buildlib/config.h.in. Here
 * each value of rdma-core 61.0's config.h.in is set one at a time, starting
 * from what a Linux build of 61.0 gives; a comment beside a value says why
 * it differs from that build. import.py installs this file as
 * include/config.h.
 */
#ifndef CONFIG_H_IN
#define CONFIG_H_IN

/* GNU C extensions: Apple clang accepts all of them. */
#define HAVE_STATEMENT_EXPR 1
#define HAVE_BUILTIN_TYPES_COMPATIBLE_P 1
#define HAVE_TYPEOF 1
#define HAVE_ISBLANK 1
#define HAVE_BUILTIN_CLZ 1
#define HAVE_BUILTIN_CLZL 1

#define PACKAGE_VERSION "61.0"

/* macOS fopen() accepts the "e" (close on exec) mode letter. */
#define STREAM_CLOEXEC "e"

/*
 * There is no /dev/infiniband on a Mac. Kept as upstream has it: only
 * try_access_device() in init.c (on the sysfs scan, which the Darwin
 * discovery never reaches) and util/open_cdev.c (replaced by the Darwin
 * layer) use it.
 */
#define RDMA_CDEV_DIR "/dev/infiniband"

/*
 * Installation prefix. Differs from the Linux build: upstream bakes in
 * CMAKE_INSTALL_PREFIX (/usr/local by default); here the Makefile may pass
 * -DRDMANY_PREFIX='"<prefix>"' (make PREFIX=...).
 */
#ifndef RDMANY_PREFIX
#define RDMANY_PREFIX "/usr/local"
#endif

/*
 * Where the provider loader reads its "driver <name>" files. Differs from
 * the Linux build (/usr/local/etc/libibverbs.d): a directory of this
 * project's own, so that this library never reads the files written for
 * another verbs library on the same Mac.
 */
#define IBV_CONFIG_DIR RDMANY_PREFIX "/etc/rdma-anywhere/libibverbs.d"

/*
 * Paths of rdma-core's other components (librdmacm, iwpmd, srp_daemon,
 * ibacm, infiniband-diags). None of them is built here and libibverbs uses
 * none of these values; they keep upstream's names under RDMANY_PREFIX so
 * that this file holds every value of config.h.in.
 */
#define RS_CONF_DIR RDMANY_PREFIX "/etc/rdma/rsocket"
#define IWPM_CONFIG_FILE RDMANY_PREFIX "/etc/iwpmd.conf"

#define SRP_DAEMON_CONFIG_FILE RDMANY_PREFIX "/etc/srp_daemon.conf"
#define SRP_DAEMON_LOCK_PREFIX RDMANY_PREFIX "/var/run/srp_daemon"

#define ACM_CONF_DIR RDMANY_PREFIX "/etc/rdma"
#define IBACM_LIB_PATH RDMANY_PREFIX "/lib/ibacm"
#define IBACM_BIN_PATH RDMANY_PREFIX "/bin"
#define IBACM_PID_FILE RDMANY_PREFIX "/var/run/ibacm.pid"
#define IBACM_PORT_BASE "ibacm-tcp.port"
#define IBACM_IBACME_PORT_FILE RDMANY_PREFIX "/var/run/" IBACM_PORT_BASE
#define IBACM_PORT_FILE RDMANY_PREFIX "/var/run/ibacm.port"
#define IBACM_LOG_FILE RDMANY_PREFIX "/var/log/ibacm.log"
#define IBACM_SERVER_BASE "ibacm-unix.sock"
#define IBACM_IBACME_SERVER_PATH RDMANY_PREFIX "/var/run/" IBACM_SERVER_BASE
#define IBACM_SERVER_PATH RDMANY_PREFIX "/var/run/ibacm.sock"

#define IBDIAG_CONFIG_PATH RDMANY_PREFIX "/etc/infiniband-diags"
#define IBDIAG_NODENAME_MAP_PATH RDMANY_PREFIX "/etc/rdma/ib-node-name-map"

/*
 * Empty: a provider named by a "driver" line or by RDMAV_DRIVERS is opened
 * by its bare file name, through the loader's own search path. Differs from
 * the Linux build (/usr/local/lib/libibverbs): the first rungs link their
 * providers into the library and load none by name.
 */
#define VERBS_PROVIDER_DIR ""
/* A Mach-O library named lib<name>-rdmav59.so loads with dlopen(). */
#define VERBS_PROVIDER_SUFFIX "-rdmav59.so"
#define IBVERBS_PABI_VERSION 59

/* Apple clang has always_inline. */
#define HAVE_FUNC_ATTRIBUTE_ALWAYS_INLINE 1

/* Differs from the Linux build: Mach-O has no ifunc (used by util/mmio.c only). */
/* #undef HAVE_FUNC_ATTRIBUTE_IFUNC */

/*
 * Differs from the Linux build: Apple clang ignores
 * __attribute__((symver)) with a warning, and Mach-O has no symbol
 * versions. Only upstream's util/symver.h reads this, and the substitute
 * compat/darwin/util/symver.h comes before it on the include path.
 */
/* #undef HAVE_FUNC_ATTRIBUTE_SYMVER */

/* Only read by neigh.c, with libnl; as in the Linux build, undefined. */
/* #undef HAVE_WORKING_IF_H */

/*
 * Differs from the Linux build: __SOCKADDR_ARG is glibc's; macOS has no
 * such union. Used by librdmacm's preload library only.
 */
/* #undef HAVE_SOCKADDR_ARG_AS_UNION */

/*
 * Operating mode for symbol versions. Differs from the Linux build
 * (HAVE_FULL_SYMBOL_VERSIONS 1): neither mode, as Mach-O has no symbol
 * versions. The exported names come from libibverbs/libibverbs.exports,
 * made by import.py from libibverbs.map.in, and compat-1_0.c is left out.
 */
/* #undef HAVE_FULL_SYMBOL_VERSIONS */
/* #undef HAVE_LIMITED_SYMBOL_VERSIONS */

/* LP64, as on 64-bit Linux. */
#define SIZEOF_LONG 8

/*
 * IOCTL_MODE "both", as in the Linux build: each command is tried in the
 * ioctl format and falls back to the write format (cmd_fallback.c). On a
 * Mac both formats reach the Darwin layer (verbs_darwin_cmd_ioctl() and
 * verbs_darwin_cmd_write()), which hands them to a provider's own command
 * transport or refuses them.
 */
#define VERBS_IOCTL_ONLY 0
#define VERBS_WRITE_ONLY 0

/* Defaults of ibacm (not built), as in the Linux build. */
#define IBACM_SERVER_MODE_UNIX 0
#define IBACM_SERVER_MODE_LOOP 1
#define IBACM_SERVER_MODE_OPEN 2
#define IBACM_SERVER_MODE_DEFAULT IBACM_SERVER_MODE_UNIX

#define IBACM_ACME_PLUS_KERNEL_ONLY_DEFAULT 0

/*
 * Not values of config.h.in, set by the build instead, for the record:
 * - no static build: _STATIC_LIBRARY_BUILD_ is not defined, so
 *   all_providers.c and static_driver.c compile to nothing;
 * - NL_KIND 0 (a CMake variable): no libnl; neigh.c is replaced by the
 *   Darwin layer and include/netlink/object-api.h is upstream's empty stub;
 * - VERBS_DEBUG is defined by the Makefile, as upstream's default build
 *   type (RelWithDebInfo) does.
 */

/*
 * The definitions a Mac lacks and that sources which must stay unchanged
 * use (strdupa, s6_addr32, st_mtim and the like). The header is in
 * compat/darwin/, first on the include path.
 */
#include <darwin-compat.h>

#endif
