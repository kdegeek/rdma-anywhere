/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * compat/linux/types.h - the names the Linux interface header
 * (rdmany/sys/linux/uapi/rdmany-abi.h) takes from <linux/types.h>,
 * for a system that has none: the Mac kernel (with kshim.h) and the
 * user-level tests on macOS. Not used on Linux, where the system's is.
 */
#ifndef RTBM_COMPAT_LINUX_TYPES_H
#define RTBM_COMPAT_LINUX_TYPES_H

#include <stdint.h>

typedef uint8_t  __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
typedef int8_t   __s8;
typedef int16_t  __s16;
typedef int32_t  __s32;
typedef int64_t  __s64;

#define __aligned_u64 __u64 __attribute__((aligned(8)))

#endif /* RTBM_COMPAT_LINUX_TYPES_H */
