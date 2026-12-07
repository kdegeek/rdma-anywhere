/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * rdmany_bridge_darwin.h - the bridge driver's requests about its members, as XNU's public source gives them
 * (bsd/net/if_bridgevar.h: BRDGADD, BRDGGIFFLGS, BRDGSIFFLGS, BRDGGIFS, struct ifbreq, struct ifbifconf, and the
 * member flag PRIVATE). That header is not part of the macOS SDK, so the layout is restated here and checked for size at
 * build time. These are the requests `ifconfig bridge0`, `ifconfig bridge0 addm en2` and (were the word compiled
 * in) `ifconfig bridge0 private en2` make; the two that read need no privilege, the two that change are root's.
 *
 * For rdmany_bridge_darwin.c (the provider's look, which only reads) and tools/rdmany_tb_bridge.c (root's tool).
 */
#ifndef RDMANY_BRIDGE_DARWIN_H
#define RDMANY_BRIDGE_DARWIN_H

#include <stdint.h>
#include <net/if.h>

#define RB_BRDGADD		0		/* add a member (struct rb_ifbreq, its name alone); root */
#define RB_BRDGGIFFLGS		2		/* get one member's flags (struct rb_ifbreq) */
#define RB_BRDGSIFFLGS		3		/* set one member's flags (struct rb_ifbreq); root */
#define RB_BRDGGIFS		6		/* get the member list (struct rb_ifbifconf) */
#define RB_IFBIF_PRIVATE	0x0800		/* the member is a private segment: it forwards to no other one */

struct rb_ifbreq {
	char ifbr_ifsname[IFNAMSIZ];		/* the member's name */
	uint32_t ifbr_ifsflags;			/* its flags */
	uint32_t ifbr_stpflags;
	uint32_t ifbr_path_cost;
	uint8_t ifbr_portno;
	uint8_t ifbr_priority;
	uint8_t ifbr_proto;
	uint8_t ifbr_role;
	uint8_t ifbr_state;
	uint32_t ifbr_addrcnt;
	uint32_t ifbr_addrmax;
	uint32_t ifbr_addrexceeded;
	uint8_t pad[32];
};

#pragma pack(4)
struct rb_ifbifconf {
	uint32_t ifbic_len;			/* the buffer's size, then the bytes filled */
	struct rb_ifbreq *ifbic_req;
};
#pragma pack()

_Static_assert(sizeof(struct rb_ifbreq) == 80, "the bridge member record is 80 bytes");
_Static_assert(sizeof(struct rb_ifbifconf) == 12, "the bridge member list request is 12 bytes in a 64-bit process");

#endif /* RDMANY_BRIDGE_DARWIN_H */
