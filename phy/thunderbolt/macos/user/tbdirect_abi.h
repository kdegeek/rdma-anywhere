/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * tbdirect_abi.h - user-space interface of the TBDirect kernel extension
 * (a direct Thunderbolt link from a Mac to another host), interface version TBD_ABI.
 *
 * Our own definition. This is the copy the library builds against
 * (tb_link_macos.c); the extension keeps its own copy (its TBDirectShared.h):
 * keep the two in step.
 */
/*
 * The kext gives a process one transmit ring and one receive ring of the
 * Mac's Thunderbolt host interface, with a path to the Mac at the other end
 * of the cable, built the way macOS's own Thunderbolt IP driver builds its
 * paths. One TBDirectLink service per cable to another host; one process per
 * link at a time. The kext carries no discovery protocol: the two processes
 * agree on the hop IDs themselves (a fixed hop on both sides, or an exchange).
 *
 * Steps (one selector each, so that a first load can stop at any step):
 *   INFO      read-only: ports, link speed, credits, max hop ID
 *   SETUP     allocate the two rings (queues), the buffers and the commands
 *   OPEN_TX   allocate the transmit path (ring -> cable); returns its wire hop
 *   OPEN_RX   allocate the receive path from the peer's wire hop to our ring
 *   ACTIVATE  program the router, start the rings, post the receive commands
 *   SEND      queue frames (offset, length in the transmit buffer)
 *   ECHO      kernel-side echo: every received frame is sent back
 *   TEARDOWN  undo everything (also done when the process closes or dies)
 * Experiments toward rings driven from the process (no effect unless called):
 *   DMA_MAP   device address of the transmit or the receive buffer
 *   KICK      the family's index-update and poll calls on our queues
 *
 * Memory shared with the process (IOConnectMapMemory64 types):
 *   TBD_MEM_TX      transmit buffer, TBD_BUF_BYTES
 *   TBD_MEM_RX      receive buffer: TBD_RX_SLOTS slots of 4 KiB, one per frame
 *   TBD_MEM_STATUS  TBD_STATUS_BYTES: struct tbd_status, then the receive log
 *   TBD_MEM_*_DESC, TBD_MEM_*_REGS      read-only views of our rings'
 *                   descriptors and register pages (valid after ACTIVATE)
 *   TBD_MEM_*_DESC_RW, TBD_MEM_*_REGS_RW  the same, writable (experiments)
 */
#ifndef RDMANY_TBDIRECT_ABI_H
#define RDMANY_TBDIRECT_ABI_H
#include <stdint.h>

#define TBD_ABI            3u            /* 2: kext 0.1.1; 3: kext 0.2.0 and 0.3.0 */
#define TBD_CLASS_NAME     "TBDirectLink"
/* Since kext 0.3.0 a cable has a second service of the same interface, with a ring pair of its own (a sibling
 * class, not a subclass: a lookup of TBD_CLASS_NAME finds one service per cable, as with 0.2.0). Both carry
 * the registry properties "TBDirect Version" and "TBDirect Channel" (0 or 1). */
#define TBD_CLASS_NAME_2   "TBDirectLink2"
#define TBD_FRAME          4096u
#define TBD_BUF_BYTES      (4u << 20)
#define TBD_RX_SLOTS       512u          /* 2 MiB of 4 KiB receive slots */
#define TBD_TX_SLOTS       1024u         /* 4 MiB of 4 KiB transmit slots, one command each */
#define TBD_STATUS_BYTES   16384u
#define TBD_RX_LOG         2048u         /* entries of the receive log, a power of two */
#define TBD_RX_LOG_OFFSET  1024u         /* byte offset of the log in the status memory */

/* One receive log entry per completed receive command, in completion order:
 * entry k is at log[k % TBD_RX_LOG], written before rx_frames becomes k + 1. */
#define TBD_LOG_SLOT(e)    ((e) & 0x3FFu)            /* receive slot that holds the frame */
#define TBD_LOG_LEN(e)     (((e) >> 10) & 0x1FFFu)   /* bytes received, as the family reports them */
#define TBD_LOG_EOF(e)     (((e) >> 23) & 0xFu)      /* end-of-frame code of the frame */
#define TBD_LOG_SOF(e)     (((e) >> 27) & 0xFu)
#define TBD_LOG_ERROR      (1u << 31)                /* completed with an error status (see last_rx_status) */
#define TBD_LOG_ENTRY(slot, len, eof, sof, err) \
	(((uint32_t)(slot) & 0x3FFu) | (((uint32_t)(len) & 0x1FFFu) << 10) | (((uint32_t)(eof) & 0xFu) << 23) | \
	 (((uint32_t)(sof) & 0xFu) << 27) | ((err) ? TBD_LOG_ERROR : 0u))

#define TBD_UNSET          0xFFFFFFFFull /* an optional scalar input left at its default */

enum {
	TBD_MEM_TX = 0,
	TBD_MEM_RX = 1,
	TBD_MEM_STATUS = 2,
	TBD_MEM_TX_DESC = 3,      /* transmit descriptor ring, read-only */
	TBD_MEM_TX_REGS = 4,      /* transmit ring's register page, read-only */
	TBD_MEM_RX_DESC = 5,
	TBD_MEM_RX_REGS = 6,
	TBD_MEM_TX_DESC_RW = 7,   /* the same four, writable */
	TBD_MEM_TX_REGS_RW = 8,
	TBD_MEM_RX_DESC_RW = 9,
	TBD_MEM_RX_REGS_RW = 10,
};

enum {
	TBD_SEL_INFO = 0,      /* out: struct tbd_info (structure output) */
	TBD_SEL_SETUP = 1,     /* in: ring_size, e2e (bit 0 transmit ring, bit 1 receive ring)
	                        *     [, tx_interrupt_mode, tx_index_mode, rx_interrupt_mode, rx_index_mode,
	                        *      tx_queue_flags, rx_queue_flags] (TBD_UNSET or absent: 2, 2, the family's
	                        *     defaults for receive, 4, 0). Modes are bit masks: 1 when the ring fills,
	                        *     2 at the last descriptor of a command, 4 at every descriptor, 8 every N.
	                        *     Queue flag 8: the ring is driven from outside (no kernel submit, no interrupt).
	                        * out: tx_ring_hop, rx_ring_hop */
	TBD_SEL_OPEN_TX = 2,   /* in: [wire_hop_low, wire_hop_high] (absent or 0: 8 .. the link's maximum)
	                        * out: tx_wire_hop */
	TBD_SEL_OPEN_RX = 3,   /* in: peer_tx_wire_hop */
	TBD_SEL_ACTIVATE = 4,  /* in: [flags] TBD_ACT_* */
	TBD_SEL_SEND = 5,      /* in: offset (a multiple of 4 KiB), length: one frame per transmit slot from
	                        *     that offset on, the last one shorter; end-of-frame code 3 on the last
	                        *     frame, 2 on the others. kIOReturnBusy when a slot's earlier frame has not
	                        *     completed (completions come in the order of submission: tx_frames_done) */
	TBD_SEL_ECHO = 6,      /* in: enable, frames_per_message */
	TBD_SEL_TEARDOWN = 7,
	TBD_SEL_DMA_MAP = 8,   /* in: 0 transmit buffer, 1 receive buffer; out: device address, length, segments */
	TBD_SEL_KICK = 9,      /* in: TBD_KICK_* bits; out: the four return codes packed, 8 bits each */
	/* since ABI 3 */
	TBD_SEL_UNLOCK = 10,   /* in: one TBD_UNLOCK_* key. Until the matching key is given the writable ring maps,
	                        *     MEM_REG and the router calls are refused. Keys are forgotten when the client closes */
	TBD_SEL_MEM_REG = 11,  /* in: address, length (caller memory, wired and mapped for the controller), ring
	                        *     (0 transmit, 1 receive: whose mapper); out: id, device address, length */
	TBD_SEL_MEM_UNREG = 12, /* in: id */
	TBD_SEL_COUNT
};

/* TBD_SEL_UNLOCK keys. RINGS32 is a statement by the caller: it writes a ring's register page only as
 * aligned 32-bit stores to the index word at +0x08 (anything else is a bus error that takes the Mac down:
 * a program built before that was known must not get the page). */
#define TBD_UNLOCK_RINGS32   0x52494E4700000020ull   /* "RING", 32 */
#define TBD_UNLOCK_ROUTER    0x524F555445520001ull   /* "ROUTER", 1: configuration spaces and arbitrary paths */
#define TBD_MAX_REGS         32u

#define TBD_ACT_NO_RX_POST   1u   /* post no receive command: the receive ring is left to the process */

#define TBD_KICK_TX_INDEX    1u   /* transmit queue: update the producer index */
#define TBD_KICK_RX_INDEX    2u   /* receive queue: update the consumer index */
#define TBD_KICK_TX_POLL     4u   /* transmit queue: look for completed descriptors */
#define TBD_KICK_RX_POLL     8u   /* receive queue: look for completed descriptors */

struct tbd_info {
	uint64_t route_string;
	uint32_t lane_port_number;
	uint32_t nhi_port_number;
	uint32_t nhi_max_credits;
	uint32_t lane_link_speed;
	uint32_t lane_link_width;
	uint32_t max_hop_id;        /* the XDomain link's "Max Hop ID" */
	uint32_t router_tb_version; /* the root router's "Thunderbolt Version" */
	uint32_t state;             /* steps done, bit per selector; TBD_STATE_* above them */
	/* since ABI 2 */
	uint32_t abi;               /* TBD_ABI */
	uint32_t rx_slots;          /* receive commands in rotation (0 before SETUP) */
	uint32_t tx_cmds;           /* transmit slots (TBD_TX_SLOTS) */
	uint32_t ring_size;
	uint32_t tx_ring_hop, rx_ring_hop, tx_wire_hop, peer_wire_hop;
};

#define TBD_STATE_STOPPING   (1u << 16)  /* a teardown is running */
#define TBD_STATE_LEAKED     (1u << 17)  /* a teardown gave up: this link is unusable until the next restart */
#define TBD_STATE_USER_RX    (1u << 18)  /* activated with TBD_ACT_NO_RX_POST */

struct tbd_status {
	volatile uint64_t rx_frames;       /* receive completions logged (good or bad, not the aborted ones) */
	volatile uint64_t rx_bytes;
	volatile uint64_t rx_messages;     /* frames with end-of-frame code 3, or echo messages */
	volatile uint64_t tx_frames_done;  /* transmit completions, SEND and echo together */
	volatile uint64_t tx_messages_done;
	volatile uint64_t rx_errors;       /* receive completions with an error status */
	volatile uint64_t tx_errors;
	volatile uint32_t last_rx_status;
	volatile uint32_t last_tx_status;
	volatile uint32_t last_rx_slot;
	volatile uint32_t last_rx_len;
	volatile uint64_t echo_sent;
	volatile uint64_t rx_last_ns;      /* kernel time of the last receive completion */
	/* since ABI 2 */
	volatile uint64_t rx_repost_errors;  /* a receive command could not be posted again */
	volatile uint64_t rx_aborted;        /* completions with the aborted status (ring stopped) */
	volatile uint32_t rx_outstanding;    /* receive commands posted, not completed */
	volatile uint32_t tx_outstanding;    /* transmit commands submitted, not completed */
	volatile uint32_t last_repost_status;
	volatile uint32_t teardown_result;   /* 0, or the status of the last teardown's wait */
	/* since ABI 3 */
	volatile uint32_t link_alive;        /* 1 while the rings' register pages may be touched. Cleared first of all
	                                      * when the link goes away (cable pulled, other host gone) or the Mac is
	                                      * about to sleep: read it before every store into a register page */
	volatile uint32_t status_abi;        /* TBD_ABI of the kext that wrote this page */
};

#endif /* RDMANY_TBDIRECT_ABI_H */
