/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * tb_link_macos_scan.h - the cables to other hosts that a kernel extension serves on this Mac (rdmany_tb,
 * interface 4, or the earlier TBDirect, interfaces 2 and 3), as the macOS frame link (phy/thunderbolt/macos/user/tb_link_macos.c)
 * finds them: a walk of the I/O registry that opens nothing and has no hardware effect. For a caller that
 * must describe the cables before any link is opened (the provider's device list on macOS). macOS only.
 */
#ifndef RDMANY_TB_LINK_MACOS_SCAN_H
#define RDMANY_TB_LINK_MACOS_SCAN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TBLINK_KEXT_UUID_MAX	40	/* a domain UUID as text (36 characters) and its terminator */
#define TBLINK_KEXT_KEY_MAX	80	/* two of them and a bar */

struct rdmany_link_tb_macos_cable {
	uint32_t index;		/* position in the order both ends compute (by the pair of domain UUIDs): the link
				 * named "<index>" is this cable */
	uint32_t end;		/* which end of the cable this host is: 1 (the lower domain UUID) or 2 */
	uint32_t cable_id;	/* the cable's name byte, as the link gives it to the engine (both ends agree) */
	uint32_t second;	/* 1: the extension offers the cable's second ring pair: the service of class
				 * ai_maurienne_rdma_anywhere_tb_Lane1 under rdmany_tb, TBDirectLink2 under
				 * TBDirect 0.3.0. Read at the walk: another process may hold it */
	uint32_t iface;		/* the interface of the extension that serves the cable: 4 (rdmany_tb), or 3 for
				 * TBDirect (whose services say 2 or 3 only once opened) */
	char key[TBLINK_KEXT_KEY_MAX];	/* the cable's key, "<lower domain UUID>|<higher>" as the registry's
					 * "Domain UUID" properties print them: the string the list is sorted by and
					 * whose hash is `fabric` (both ends compute the same) */
	char peer[TBLINK_KEXT_UUID_MAX];	/* the far end's domain UUID, as its XDomain link's "Domain UUID" */
};

/* The cables present now, in the common order: up to max entries, their count returned (0 when there is
 * none or the registry cannot be read). */
int rdmany_link_tb_macos_scan(struct rdmany_link_tb_macos_cable *out, int max);

#ifdef __cplusplus
}
#endif

#endif
