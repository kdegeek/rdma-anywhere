/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for <linux/ip.h>, absent on macOS: struct iphdr for verbs.c. */
#ifndef RDMANY_DARWIN_LINUX_IP_H
#define RDMANY_DARWIN_LINUX_IP_H

#include <linux/types.h>

/*
 * The IPv4 header without options (RFC 791), 20 bytes, under the names
 * Linux gives its fields. The first byte holds the version in its high
 * four bits and the header length (in 32-bit words) in its low four bits;
 * the order of the two bit-fields follows the byte order of the target.
 */
struct iphdr {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	__u8 ihl:4,
	     version:4;
#elif __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	__u8 version:4,
	     ihl:4;
#else
#error "linux/ip.h: unknown byte order"
#endif
	__u8 tos;
	__be16 tot_len;
	__be16 id;
	__be16 frag_off;
	__u8 ttl;
	__u8 protocol;
	__sum16 check;
	__be32 saddr;
	__be32 daddr;
};

_Static_assert(sizeof(struct iphdr) == 20, "linux/ip.h: struct iphdr");

#endif /* RDMANY_DARWIN_LINUX_IP_H */
