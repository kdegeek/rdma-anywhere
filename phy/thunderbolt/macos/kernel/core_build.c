/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * core_build.c - compiles the Linux link core into the extension in place,
 * without a copy of it here. The build names the file on its command line:
 *   -DRTBM_CORE_C='"<path>/rdmany/linkcore/linkcore.c"'
 * with this directory, compat/ and rdmany/sys/linux/uapi on the
 * include path, KERNEL defined and __KERNEL__ not (see NOTES.md).
 */
#ifndef RTBM_CORE_C
#error "define RTBM_CORE_C to the quoted path of the link core's linkcore.c"
#endif
#include RTBM_CORE_C
