/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for <linux/types.h>, absent on macOS: the kernel ABI's types. */
#ifndef RDMANY_DARWIN_LINUX_TYPES_H
#define RDMANY_DARWIN_LINUX_TYPES_H

/*
 * The fixed-size integers of Linux's user-space interface, on the C types
 * Linux gives them on its 64-bit targets: __u64 is unsigned long long, so
 * that printf formats written for Linux stay right. The byte-order names
 * (__be*, __le*) are plain integers, as they are to every compiler but the
 * kernel's checker.
 */
typedef unsigned char __u8;
typedef signed char __s8;
typedef unsigned short __u16;
typedef signed short __s16;
typedef unsigned int __u32;
typedef signed int __s32;
typedef unsigned long long __u64;
typedef signed long long __s64;

typedef __u16 __le16;
typedef __u16 __be16;
typedef __u32 __le32;
typedef __u32 __be32;
typedef __u64 __le64;
typedef __u64 __be64;

typedef __u16 __sum16;
typedef __u32 __wsum;

/* 64-bit fields of the kernel ABI: 8-byte aligned on every target. */
typedef __u64 __aligned_u64 __attribute__((aligned(8)));
typedef __be64 __aligned_be64 __attribute__((aligned(8)));
typedef __le64 __aligned_le64 __attribute__((aligned(8)));

/* verbs.h is also read by C++ programs: C11 spelling only for C. */
#ifndef __cplusplus
_Static_assert(sizeof(__u8) == 1 && sizeof(__u16) == 2 &&
	       sizeof(__u32) == 4 && sizeof(__u64) == 8,
	       "linux/types.h: integer sizes");
_Static_assert(_Alignof(__aligned_u64) == 8, "linux/types.h: alignment");
#endif

#endif /* RDMANY_DARWIN_LINUX_TYPES_H */
