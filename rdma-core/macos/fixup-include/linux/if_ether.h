/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for <linux/if_ether.h>, absent on macOS: ETH_ALEN for verbs.h. */
#ifndef RDMANY_DARWIN_LINUX_IF_ETHER_H
#define RDMANY_DARWIN_LINUX_IF_ETHER_H

#include <linux/types.h>

/* Octets in an Ethernet (MAC) address; macOS calls it ETHER_ADDR_LEN. */
#define ETH_ALEN 6

#endif /* RDMANY_DARWIN_LINUX_IF_ETHER_H */
