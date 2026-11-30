/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for glibc names macOS lacks (not headers); config.h includes it. */
#ifndef RDMANY_DARWIN_COMPAT_H
#define RDMANY_DARWIN_COMPAT_H

#ifdef __APPLE__

/*
 * Most sources include config.h before any system header; a few reach it
 * later, through a ccan or util header (dynamic_driver.c, util/util.c, the
 * ccan sources). Each definition below is right in either position: what
 * it needs it includes here, and every system header has its include
 * guard.
 */
#include <alloca.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <netinet/in.h>

/*
 * strdupa(): a copy of a string in the caller's stack frame (glibc). Used
 * by dynamic_driver.c (load_drivers) and the ping-pong examples.
 */
#ifndef strdupa
#define strdupa(_s)                                                            \
	({                                                                     \
		const char *__strdupa_src = (_s);                              \
		size_t __strdupa_len = strlen(__strdupa_src) + 1;              \
		char *__strdupa_dst = alloca(__strdupa_len);                   \
		(char *)memcpy(__strdupa_dst, __strdupa_src, __strdupa_len);   \
	})
#endif

/*
 * struct in6_addr seen as four 32-bit words (verbs.c). macOS has the
 * member but names it s6_addr32 only inside its kernel.
 */
#ifndef s6_addr32
#define s6_addr32 __u6_addr.__u6_addr32
#endif

/*
 * IN6_IS_ADDR_V4MAPPED() that, as glibc's, accepts any pointer to the
 * 16 bytes of an address: verbs.c (ipv6_addr_v4mapped) passes
 * &a->s6_addr32, a pointer to the array of words, which macOS's macro
 * (it dereferences (a)->s6_addr) does not accept.
 */
#undef IN6_IS_ADDR_V4MAPPED
#define IN6_IS_ADDR_V4MAPPED(_a)                                               \
	({                                                                     \
		const struct in6_addr *__v4m_a =                               \
			(const struct in6_addr *)(const void *)(_a);           \
		__v4m_a->__u6_addr.__u6_addr32[0] == 0 &&                      \
			__v4m_a->__u6_addr.__u6_addr32[1] == 0 &&              \
			__v4m_a->__u6_addr.__u6_addr32[2] == htonl(0xffff);    \
	})

/*
 * The modification time of struct stat as a struct timespec (init.c,
 * setup_sysfs_uverbs). macOS names it st_mtimespec.
 */
#ifndef st_mtim
#define st_mtim st_mtimespec
#endif

#endif /* __APPLE__ */

#endif /* RDMANY_DARWIN_COMPAT_H */
