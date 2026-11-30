/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * wire.h - what the cable backends put on a frame link: the burst header and
 * what follows it. Shared by the backend that builds and reads bursts
 * (backend_link.c) and by the link driver that routes them between hosts
 * (link_route.c). the engine's design notes, sections 14.2 and 15.
 *
 * A burst is one or more consecutive frames, all of RDMANY_LINK_FRAME bytes but the
 * last; its first 32 bytes are a header. All integers little-endian.
 *
 * The routing fields occupy what was the header's reserved space (the 16-bit
 * `flags` and the last 8 bytes) until 2026-11-28: a peer built before that
 * writes zeros there and ignores them on receipt, so a link with no routing
 * in use is unchanged. Destination 0 means "the host at the other end of the
 * cable", which is every burst of such a peer.
 */
#ifndef RDMANY_WIRE_H
#define RDMANY_WIRE_H

#include <stdint.h>

#define RDMANY_WIRE_MAGIC        0x544D4452u      /* bytes "RDMT" */

/* Burst kinds. 1 to 4 are the backend's; 5 and 6 exist only between routing
 * link drivers: 5 wraps raw frames (a relay then needs no knowledge of the
 * backend's operations: every unit on a routed cable is a burst), 6 is a
 * node's beacon, sent to every node (destination TBW_DST_ALL) so that each
 * learns who is reachable by which cable and how far. */
enum { TBK_HELLO = 1, TBK_OPS = 2, TBK_ACK = 3, TBK_BYE = 4, TBK_RAWSEG = 5, TBK_NODE = 6 };
#define TBW_DST_ALL     255u             /* every node (beacons); node numbers are 1 to 254 */

/* Header flags */
#define TBW_F_ROUTED    0x0001u          /* dst, src, ttl and hops are meaningful */
#define TBW_F_RAW       0x0002u          /* OPS: `raw_len` bytes follow this burst as raw frames (operation type 2) */

#define TBW_TTL_DEFAULT 8u               /* hops a routed burst may take */

struct rdmany_wire_bhdr {
	uint32_t magic;
	uint16_t kind;
	uint16_t flags;         /* TBW_F_* */
	uint32_t fseq;          /* frames this end sent before this burst */
	uint32_t ack;           /* frames of the other end consumed: its next sequence expected */
	uint32_t len;           /* bytes of the burst, this header included; a multiple of 16 */
	uint32_t stag;          /* low half of the sender's session */
	uint8_t dst;            /* destination node, 0: the host at the other end of the cable */
	uint8_t src;            /* source node, 0: not said */
	uint8_t ttl;            /* hops left; a relay forwards only while it is above 1 */
	uint8_t hops;           /* relays passed so far */
	uint32_t raw_len;       /* TBW_F_RAW: bytes of raw frames that follow; TBK_RAWSEG: bytes of raw data in this burst */
};

struct rdmany_wire_hello {
	uint64_t session;
	uint64_t echo;          /* the receiver's session as the sender knows it, 0: none */
	uint32_t port;
	uint32_t area_log2;     /* 0: no receive area registered */
	uint32_t rx_window;     /* frames the sender of this hello keeps readable */
	uint32_t features;      /* RDMANY_WIRE_F_* */
	uint64_t area_bus;
	uint64_t lanes;         /* RDMANY_WIRE_F_LANES: the lane word below; 0 otherwise (was reserved: written 0 and ignored
				 * by every build before 2026-11-29) */
};
#define RDMANY_WIRE_HELLO_LEN    (sizeof(struct rdmany_wire_bhdr) + sizeof(struct rdmany_wire_hello))

/* Hello features */
#define RDMANY_WIRE_F_RAW        1u               /* raw operations are understood */
#define RDMANY_WIRE_F_HWFC       2u               /* frames toward this end need no window: its link holds them back itself */
#define RDMANY_WIRE_F_KEEPALIVE  4u               /* this end sends a frame at least every keep-alive period and expects the same */
#define RDMANY_WIRE_F_LANES      8u               /* `lanes` is meaningful: the sender's striped link wrote it (link_stripe.c) */

/* The lane word: what a striped link says of its lanes, written by link_stripe.c into every hello that
 * leaves through it (the backend writes 0). A lane is named by its index in the lane list, which both ends
 * must order alike (cables in the order both compute, each with the ring pairs of the list). */
#define RDMANY_WIRE_LW_HELD(w)     ((uint32_t)(w) & 0xFFu)              /* lanes the sender holds for this peer and listens
								* on; a lane it has open but may still let go (an
								* end whose rings do not add waits for the peer's
								* word: RDMANY_WIRE_F_RINGS_ADD) is not in it */
#define RDMANY_WIRE_LW_HEARD(w)    ((uint32_t)((w) >> 8) & 0xFFu)       /* lanes on which it received a frame of the session
								* whose tag folds to RDMANY_WIRE_LW_FOLLOWED */
#define RDMANY_WIRE_LW_COUNT(w)    (((uint32_t)((w) >> 16) & 0xFu) + 1) /* entries of the sender's lane list */
#define RDMANY_WIRE_LW_VERSION(w)  ((uint32_t)((w) >> 20) & 0xFu)       /* 1 */
#define RDMANY_WIRE_LW_FOLLOWED(w) ((uint32_t)((w) >> 24) & 0xFFu)      /* the session tag it follows, folded (rdmany_wire_lw_fold) */
#define RDMANY_WIRE_LW_CABLE(w, c) ((uint32_t)((w) >> (32 + 8 * (c))) & 0xFFu)  /* the cable name (struct rdmany_link_end fabric) of
								* its cable of rank c, 0 to 3 */
#define RDMANY_WIRE_LW_CABLES      4u
#define RDMANY_WIRE_LW_MAKE(held, heard, count, followed) \
	((uint64_t)((held) & 0xFFu) | (uint64_t)((heard) & 0xFFu) << 8 | (uint64_t)(((count) - 1) & 0xFu) << 16 | \
	 (uint64_t)1 << 20 | (uint64_t)((followed) & 0xFFu) << 24)
static inline uint32_t rdmany_wire_lw_fold(uint32_t stag)
{
	return (stag ^ (stag >> 8) ^ (stag >> 16) ^ (stag >> 24)) & 0xFFu;
}
#define RDMANY_WIRE_F_KEEPS_RX   16u              /* this end's receive ring outlives its process: a lane it leaves is kept, and its
					  * next process takes it as it is, the controller's end-to-end count included
					  * (the link says so: RDMANY_LINK_CAP_KEEPS_RX). 0: it makes its receive ring anew for
					  * each process. Read by the peer's link (link.h, peer_keeps_rx) */
#define RDMANY_WIRE_F_RINGS_ADD  64u             /* with RDMANY_WIRE_F_LANES: this end's sending rate grows with its lanes, each ring
					  * pair having a ceiling of its own (an AMD host router: the link says so,
					  * RDMANY_LINK_CAP_RINGS_ADD). Written by link_stripe.c. A peer whose rings do not add
					  * holds a second lane toward this end only when this bit is set: this end will
					  * send on it. 0: an older build, or rings that do not add (an Intel host
					  * interface, a Mac) */

struct rdmany_wire_beacon {
	uint64_t session;       /* of the node's process: a new value is a node that started again */
	uint32_t cables;        /* cables the node holds */
	uint32_t rsvd;
};
#define RDMANY_WIRE_BEACON_LEN   (sizeof(struct rdmany_wire_bhdr) + sizeof(struct rdmany_wire_beacon))

struct rdmany_wire_op {
	uint32_t type;
	uint32_t len;           /* data bytes that follow, then padding to 16 */
	uint64_t off;           /* window offset */
};
#define RDMANY_WIRE_OP_WRITE     1u
#define RDMANY_WIRE_OP_RAW       2u               /* the data follows this burst as raw frames */

_Static_assert(sizeof(struct rdmany_wire_bhdr) == 32, "burst header");
_Static_assert(sizeof(struct rdmany_wire_hello) == 48, "hello");
_Static_assert(sizeof(struct rdmany_wire_op) == 16, "operation header");

#endif /* RDMANY_WIRE_H */
