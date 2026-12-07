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
 * The routing fields are the 16-bit `flags` and the header's last 8 bytes.
 * Destination 0 means "the host at the other end of the cable", which is every
 * burst of a link with no routing in use.
 *
 * Stage R2 (go-back-N over the burst sequence; backend_link.c, "Reliable link, stage R2"), between two ends whose
 * hellos both carry RDMANY_WIRE_F_RESEND:
 *   - every unit (a burst, or a single frame) but a hello carries a check of itself in `raw_len` (TBW_F_SUM,
 *     rdmany_wire_sum). Raw operations are not used then, so `raw_len` is free in every unit;
 *   - acknowledgements and padding frames take no place in the sequence (TBW_F_NOSEQ): only hellos, operations
 *     and goodbyes are counted by `fseq`, kept by the sender until acknowledged, and sent again;
 *   - a receiver that finds a unit lost or damaged sends a request to send again (TBW_F_NAK, also TBW_F_NOSEQ):
 *     `ack` is the first frame it lacks, `fseq` the number of its requests so far.
 * A peer that does not announce RDMANY_WIRE_F_RESEND never gets any of these.
 */
#ifndef RDMANY_WIRE_H
#define RDMANY_WIRE_H

#include <stdint.h>
#include <string.h>

#include "rdmany/crc32c.h"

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
#define TBW_F_NAK       0x0004u          /* stage R2: "your frames from `ack` on were lost or came damaged here: send
					  * them again"; `fseq` is the sender's count of such requests (with TBW_F_NOSEQ) */
#define TBW_F_SUM       0x0008u          /* stage R2: `raw_len` holds the unit's check (rdmany_wire_sum); 0, and not verified,
					  * between two ends that both asked to go without it (RDMANY_WIRE_F_NOCHECK) */
#define TBW_F_NOSEQ     0x0010u          /* stage R2: the frame takes no place in the sequence (an acknowledgement, a
					  * padding frame, a request to send again): its receiver neither expects nor
					  * acknowledges it, and its sender never sends it again */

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
	uint64_t lanes;         /* RDMANY_WIRE_F_LANES: the lane word below; 0 otherwise */
};
#define RDMANY_WIRE_HELLO_LEN    (sizeof(struct rdmany_wire_bhdr) + sizeof(struct rdmany_wire_hello))

/* Hello features */
#define RDMANY_WIRE_F_RAW        1u               /* raw operations are understood: every end sets it, and none reads it (a peer
					  * of another version is refused at the transport's header) */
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
					  * send on it. 0: rings that do not add (an Intel host interface, a Mac) */
#define RDMANY_WIRE_F_RESEND     128u             /* stage R2: this end keeps what it sends until acknowledged and sends it again
					  * when asked, checks every unit (CRC-32C: rdmany_wire_sum), and asks for what it lost (see
					  * above). Between two ends that both say so, a lost or damaged frame costs a resend
					  * instead of the link; toward an end that does not, the link fails at the first one
					  * (R1). Bit 32 is not used */
#define RDMANY_WIRE_F_NOCHECK    256u             /* with RDMANY_WIRE_F_RESEND: this end asks that units go without their check, for
					  * benchmarks only (RDMANY_LINK_R2_NOCHECK=1: backend_link.c). Honoured only between
					  * two ends that both say so; otherwise every unit carries its check and every check
					  * is verified, both ways */
#define RDMANY_WIRE_F_RMA        512u            /* one-sided operations (the engine's design notes, section 22): this end applies
					  * the requests RDMANY_WIRE_OP_RREQ (RDMA write, the write of a write with immediate, read)
					  * and answers with RDMANY_WIRE_OP_RRSP. Toward a peer that does not say so, none is sent:
					  * the request fails as a remote invalid request (verbs_front.c). A send with immediate
					  * needs no bit: its immediate is in the transport's record (RDMANY_REC_IMM) */
#define RDMANY_WIRE_F_ATOMIC     1024u           /* atomics (with RDMANY_WIRE_F_RMA): this end executes the requests RDMANY_WIRE_RK_FADD and
					  * RDMANY_WIRE_RK_CSWAP and answers with RDMANY_WIRE_RK_ARES. Toward a peer that does not say so,
					  * none is sent: the request fails as a remote invalid request (verbs_front.c) */
#define RDMANY_WIRE_F_MW         2048u           /* the responder invalidates on a send with invalidate (reserved: not yet) */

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
#define RDMANY_WIRE_OP_RREQ      3u               /* a one-sided request (struct rdmany_wire_rop), its data in the burst */
#define RDMANY_WIRE_OP_RREQ_RAW  4u               /* the same, its data following as raw frames (reserved: not yet sent) */
#define RDMANY_WIRE_OP_RRSP      5u               /* a response to one (struct rdmany_wire_rop), its data in the burst */
#define RDMANY_WIRE_OP_RRSP_RAW  6u               /* the same, raw (reserved: not yet sent) */

/*
 * The header of a one-sided operation (RDMANY_WIRE_F_RMA): a struct rdmany_wire_op, then 32 bytes more. `len` counts the data that
 * follows the whole 48 bytes, padded to 16. A header may lie across two frames; its data too.
 *
 * Requests (RDMANY_WIRE_OP_RREQ) of a queue pair carry its request number `rseq`, one per work request (every segment of a
 * request carries the same), in the order posted. The responder applies them in that order and checks each segment
 * on its own against its table of keys (backend_link.c, "One-sided operations"): nothing the requester says is
 * trusted. Responses (RDMANY_WIRE_OP_RRSP) name the requester's queue pair in `dst_qpn`.
 */
struct rdmany_wire_rop {
	uint32_t type;          /* RDMANY_WIRE_OP_RREQ, RDMANY_WIRE_OP_RRSP */
	uint32_t len;           /* data bytes of this segment that follow */
	uint64_t raddr;         /* request: the responder's address of this segment's first byte; read data: its offset in
				 * the read; else 0 */
	uint32_t rkey;          /* request: the key; else 0 */
	uint32_t dst_qpn;       /* the queue pair it is for */
	uint32_t src_qpn;       /* the queue pair that sends it */
	uint32_t rseq;          /* request: its number; response: the request answered (ACK: every one up to it) */
	uint8_t kind;           /* RDMANY_WIRE_RK_* */
	uint8_t flags;          /* RDMANY_WIRE_RF_* */
	uint8_t code;           /* NAK: RDMANY_WIRE_RNAK_* */
	uint8_t rsvd0;          /* 0 */
	uint32_t imm;           /* 0 (reserved; it carried the immediate until the immediate moved into the record) */
	uint32_t total;         /* the whole request's length (a read: the length asked) */
	uint32_t mseq;          /* 0 (reserved, as imm) */
};
#define RDMANY_WIRE_ROP_LEN      48u

/* kinds */
#define RDMANY_WIRE_RK_WRITE     1u               /* request: data for [raddr, raddr + len) */
#define RDMANY_WIRE_RK_READ      2u               /* request: send back `total` bytes from raddr */
#define RDMANY_WIRE_RK_CSWAP     3u               /* request (RDMANY_WIRE_F_ATOMIC): compare and swap the 8 bytes at raddr; its data, 16
					  * bytes: the value compared, then the value stored if equal (each a 64-bit integer,
					  * little-endian); `total` 8 */
#define RDMANY_WIRE_RK_FADD      4u               /* request (RDMANY_WIRE_F_ATOMIC): add to the 8 bytes at raddr; its data, 16 bytes: the value
					  * added, then 0; `total` 8 */
/* 5 is not used */
#define RDMANY_WIRE_RK_ACK       8u               /* response: every request of the queue pair up to `rseq` was applied */
#define RDMANY_WIRE_RK_NAK       9u               /* response: request `rseq` was refused (`code`); every one before it was applied,
					  * none after it will be */
#define RDMANY_WIRE_RK_RDATA     10u              /* response: data of read `rseq`, at offset `raddr` of it */
#define RDMANY_WIRE_RK_ARES      11u              /* response: the 8 bytes atomic `rseq` found at its address (little-endian) */
#define RDMANY_WIRE_ATOMIC_OPS   16u              /* the data of an atomic request */

/* flags */
#define RDMANY_WIRE_RF_FIRST     1u               /* the first segment of its request */
#define RDMANY_WIRE_RF_LAST      2u               /* the last segment of its request */
#define RDMANY_WIRE_RF_ACKREQ    4u               /* the requester asks for an acknowledgement once this request is applied */
#define RDMANY_WIRE_RF_IMM       8u               /* on a write's last segment only: a record with an immediate follows this write
					  * on its queue pair's channel (RDMANY_TAIL_WRITE), whose length the responder takes
					  * from this write once all of it was applied (backend_link.c) */
#define RDMANY_WIRE_RF_INV       16u              /* reserved: not yet (a key to invalidate will take a tail flag of the record) */

/* NAK codes: what the requester's completion says. Never why exactly: that stays in the responder's line, so that a
 * NAK does not tell a guesser which keys exist */
#define RDMANY_WIRE_RNAK_INV_REQ 1u               /* IBV_WC_REM_INV_REQ_ERR */
#define RDMANY_WIRE_RNAK_ACCESS  2u               /* IBV_WC_REM_ACCESS_ERR */
#define RDMANY_WIRE_RNAK_OP      3u               /* IBV_WC_REM_OP_ERR */
#define RDMANY_WIRE_RNAK_QP_ERR  4u               /* the responder's queue pair is in the error state: IBV_WC_RETRY_EXC_ERR */
/* Datagrams (the engine's design notes, section 24; operation types 8 to 11 and hello bit 4096 are this work's). Neither
 * goes through the window: `off` is 0, and `len` counts what follows the operation header (then padding to 16).
 * Sent only toward a peer whose hello carries RDMANY_WIRE_F_DGRAM: toward one without it (a build without datagrams, or
 * RDMANY_UD=0 there) the send fails instead. */
#define RDMANY_WIRE_OP_DGRAM     8u               /* a datagram: its 64-byte header (struct rdmany_dgram's layout, rdmany/backend.h:
					  * the fields in that order, little-endian), then its payload, at most
					  * RDMANY_WIRE_DGRAM_MAX bytes. Never cut over two bursts; it may straddle frames */
#define RDMANY_WIRE_OP_GIDANN    9u               /* this end's GIDs: struct rdmany_wire_gidann, then `count` GIDs of 16 bytes */
#define RDMANY_WIRE_DGRAM_HDR    64u
#define RDMANY_WIRE_DGRAM_MAX    4096u            /* a datagram's payload: the port's MTU */
#define RDMANY_WIRE_F_DGRAM      4096u            /* hello: this end takes RDMANY_WIRE_OP_DGRAM and RDMANY_WIRE_OP_GIDANN */

struct rdmany_wire_gidann {
	uint8_t node;           /* the sender's node with routing, else 0 */
	uint8_t count;          /* GIDs that follow, at most RDMANY_WIRE_GIDANN_MAX */
	uint16_t rsvd;
	uint32_t rsvd2;
};
#define RDMANY_WIRE_GIDANN_MAX   8u

_Static_assert(sizeof(struct rdmany_wire_bhdr) == 32, "burst header");
_Static_assert(sizeof(struct rdmany_wire_hello) == 48, "hello");
_Static_assert(sizeof(struct rdmany_wire_op) == 16, "operation header");
_Static_assert(sizeof(struct rdmany_wire_rop) == RDMANY_WIRE_ROP_LEN, "one-sided operation header");
_Static_assert(sizeof(struct rdmany_wire_gidann) == 8, "GID announcement");

/* Stage R2's check of a unit: the CRC-32C (crc32c.h) of its header and of the `n` bytes that follow the header in the
 * unit (its body; n is the unit's length less the header). The header is taken with the fields a relay changes on the
 * way (link_route.c: TBW_F_ROUTED, dst, src, ttl, hops) and the check's own field (`raw_len`) as 0. A standard
 * function, the same on every system (hardware where the processor has it, a table elsewhere: crc32c.h): it is there
 * to find a frame that is missing, out of place or damaged without the link saying so, and faults of the layers above
 * the link (a frame handed out of its place), not to resist a forger (the peer is trusted). Its cost is per byte, at
 * both ends. */
static inline uint32_t rdmany_wire_sum(const struct rdmany_wire_bhdr *hdr, const uint8_t *body, size_t n)
{
	struct rdmany_wire_bhdr h = *hdr;

	h.flags &= (uint16_t)~TBW_F_ROUTED;
	h.dst = h.src = h.ttl = h.hops = 0;
	h.raw_len = 0;
	return rdmany_crc32c(rdmany_crc32c(0, &h, sizeof(h)), body, n);
}

#endif /* RDMANY_WIRE_H */
