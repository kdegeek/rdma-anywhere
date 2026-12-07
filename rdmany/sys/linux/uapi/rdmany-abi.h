/* SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR Linux-OpenIB) */
/*
 * rdmany_tb-abi.h - user-kernel interface of the rdmany_tb RDMA device.
 *
 * rdmany_tb registers one RDMA device per cable position: a host that the
 * stock Thunderbolt/USB4 driver sees on one port of one host interface. The
 * device has one port, no protocol flag, and accepts unreliable-connected
 * queue pairs. Queue pairs and completion queues live in the provider; what
 * the kernel gives a process is LANES: a transmit and a receive ring of the
 * host interface with a path to the other host, mapped into the process.
 *
 * Everything here goes through the device's command descriptor: one
 * driver-specific method (RDMANY_TB_METHOD_CMD) of the device object, with a
 * request and a response buffer, and mmap() with the keys a claim returns.
 *
 * A lane's life:
 *   CLAIM     rings, wire hops and buffers, or the adoption of a lane that a
 *             previous owner left with the same geometry
 *   START     the rings run: receive descriptors may be given
 *   PATHS     the router is programmed: the lane is QUIET
 *   HEARD     asked by the provider once its hello was answered: the kernel
 *             checks that a clean frame came in, and the lane is HEARD
 *             (struct rdmany_tb_heard: and what the peer's hello said of its
 *             receive ring, kept with the lane until the peer's host goes)
 *   UNLOCK    only once HEARD: the process may write descriptors (and then
 *             the index registers) itself
 *   RELEASE   the owner leaves. With transmit descriptors pending the lane is
 *             PARKED: rings and paths are kept and the kernel sinks what
 *             arrives. Nothing is deactivated over pending frames.
 *
 * When the other host goes, every lane of the position ends for its owner
 * (link_alive 0, reason RDMANY_TB_END_PEER), also once the host is back: the
 * owner releases it and claims again. A lane released with frames pending is
 * parked; when the host is back its paths are enabled again, what was pending
 * leaves, and the next claim of its geometry adopts it. Where the controller
 * tolerates it, such a lane is torn down instead if the host has not come
 * back after a delay (the module's lost_teardown_ms).
 *
 * While QUIET: only the kernel writes descriptors and indexes, and at most
 * one transmit descriptor may be outstanding (none where the position's
 * policy forbids sending first).
 *
 * UNSTABLE until 1.0: checked through RDMANY_TB_UVERBS_ABI_VERSION.
 */
#ifndef RDMANY_TB_ABI_H
#define RDMANY_TB_ABI_H

#include <linux/types.h>

/*
 * This interface: completion events, HEARD with the peer's word, queue pairs numbered by the module, random
 * region keys. A provider and a module of different interfaces refuse each other with a line.
 */
#define RDMANY_TB_UVERBS_ABI_VERSION 2

#define RDMANY_TB_FRAME        4096u
#define RDMANY_TB_MAX_CHUNKS   16u
#define RDMANY_TB_POST_MAX     32u
#define RDMANY_TB_MAX_LANES    4u          /* per cable position */
#define RDMANY_TB_DEFAULT_HOP  10u         /* wire hop, both directions */
#define RDMANY_TB_DEFAULT_RING 256u
#define RDMANY_TB_DEFAULT_TX   (4u << 20)
#define RDMANY_TB_DEFAULT_CHUNK (1u << 20)
#define RDMANY_TB_GID_TBL_LEN  4
#define RDMANY_TB_MAX_AH       16384u      /* address handles per device: each a record in the kernel, nothing more */
#define RDMANY_TB_MAX_INLINE   256u
/*
 * A queue pair's number, given by the device: generation << RDMANY_TB_QPN_INDEX_BITS | index, the lowest free
 * index from 2 to 2^16 - 2, unique on the device among every process's queue pairs, and a random 8-bit
 * generation other than the last at that index. The provider asks with qpn 0 in struct rdmany_tb_create_qp.
 */
#define RDMANY_TB_QPN_INDEX_BITS 16u
#define RDMANY_TB_MAX_QP       ((1u << RDMANY_TB_QPN_INDEX_BITS) - 3)  /* indices 2 to 2^16 - 2 */
#define RDMANY_TB_MAX_CQ       4096u
#define RDMANY_TB_MAX_MR       4096u       /* regions per device */
/* A region's key (lkey = rkey): index << RDMANY_TB_KEY_SHIFT | tag, the index from 1 to RDMANY_TB_KEY_INDEX_MAX and
 * unique across the module's devices, the tag random and never the one its index had before. The provider engine's
 * format (its own key shift is this one). Every key is of it. */
#define RDMANY_TB_KEY_SHIFT    18
#define RDMANY_TB_KEY_TAG_MASK ((1u << RDMANY_TB_KEY_SHIFT) - 1)
#define RDMANY_TB_KEY_INDEX_MAX 16383u
#define RDMANY_TB_MAX_SRQ      1024u       /* shared receive queues per device */
#define RDMANY_TB_MAX_WR       4096u
#define RDMANY_TB_MAX_MSG      16773120u   /* the port's largest message: the provider's engine's largest */
#define RDMANY_TB_MAX_SGE      8u          /* send and receive entries per request: the provider engine's limit */
#define RDMANY_TB_MAX_RD       16u         /* reads at once per queue pair, each way: the provider engine's */

/* lane states (struct rdmany_tb_status.state) */
#define RDMANY_TB_ST_NONE      0u
#define RDMANY_TB_ST_SETUP     1u          /* rings, hops, buffers allocated */
#define RDMANY_TB_ST_RINGS     2u          /* rings started */
#define RDMANY_TB_ST_QUIET     3u          /* paths enabled, nothing heard */
#define RDMANY_TB_ST_HEARD     4u          /* a clean frame came in */
#define RDMANY_TB_ST_PARKED    5u          /* no owner; rings and paths kept; the kernel sinks */
#define RDMANY_TB_ST_STOPPED   6u          /* torn down */
#define RDMANY_TB_ST_DESTROYED 7u          /* the host interface went away */

#define RDMANY_TB_END_RELEASE  1u          /* asked for, or the owner went */
#define RDMANY_TB_END_PEER     2u          /* the other host went away */
#define RDMANY_TB_END_HOST     3u          /* the host interface is going away, or the system sleeps */
#define RDMANY_TB_END_FORCED   4u          /* torn down by root over pending frames */
/*
 * the module is about to reset the host interface itself (its policy auto_reset at 2): the
 * lane's rings and paths stay as they are until the stock driver's unbind, which waits for every
 * process that holds the device; release the lane and close the device
 */
#define RDMANY_TB_END_RESET    5u

/* IOMMU domain of the host interface: what a wrong descriptor address does */
#define RDMANY_TB_IOMMU_NONE       0u
#define RDMANY_TB_IOMMU_IDENTITY   1u
#define RDMANY_TB_IOMMU_TRANSLATED 2u
#define RDMANY_TB_IOMMU_SOFT       3u      /* a software cable: no controller */

/* Descriptor word of the public host-interface layout (16-byte descriptor, +8). */
#define RDMANY_TB_D_LEN_MASK   0x00000FFFu /* 0 = 4096 */
#define RDMANY_TB_D_EOF_SHIFT  12
#define RDMANY_TB_D_SOF_SHIFT  16
#define RDMANY_TB_D_CRC        (1u << 20)
#define RDMANY_TB_D_DONE       (1u << 21)
#define RDMANY_TB_D_POSTED     (1u << 22)  /* on a receive result: buffer overrun */
#define RDMANY_TB_D_INTERRUPT  (1u << 23)
#define RDMANY_TB_D_USER_MASK  0x000FFFFFu

struct rdmany_tb_desc {
	__aligned_u64 addr;
	__u32 word;
	__u32 time;
};

/* The status page of a lane, mapped read-only. link_alive is cleared before
 * anything else when the lane ends: read it before every doorbell. */
struct rdmany_tb_status {
	__u32 abi;
	__u32 link_alive;
	__u32 state;                /* RDMANY_TB_ST_* */
	__u32 reason;               /* RDMANY_TB_END_* */
	__aligned_u64 posts;
	__aligned_u64 kicks;
	__aligned_u64 tx_posted;
	__aligned_u64 rx_posted;
	__aligned_u64 sunk;         /* frames given back unread while parked */
	__u32 unlock;               /* RDMANY_TB_UNLOCKED_* */
	__u32 reserved;
};

/* ---- the context -------------------------------------------------------------------- */

struct rdmany_tb_alloc_ucontext_resp {
	__u32 abi;                  /* RDMANY_TB_UVERBS_ABI_VERSION */
	__u32 features;             /* RDMANY_TB_FEAT_* */
	__u32 iommu;                /* RDMANY_TB_IOMMU_* */
	__u32 trust_max;            /* highest trust level this caller may ask: 0, 1 or 2 */
	__u32 ctrl_vendor;          /* this host's controller (PCI identifiers) */
	__u32 ctrl_device;
	__u32 peer_vendor;          /* as the other host announces itself */
	__u32 peer_device;
	__u32 link_speed;           /* Gb/s per wire lane, as the stock driver reports it */
	__u32 link_width;
	__u32 max_hop_out;
	__u32 max_hop_in;
	__u32 ring_count;           /* rings of the host interface */
	__u32 flags;                /* RDMANY_TB_POS_* */
	__aligned_u64 route;
	__u8 local_uuid[16];
	__u8 remote_uuid[16];
};

/* Feature bits (struct rdmany_tb_alloc_ucontext_resp.features). Bits 1, 2, 16 and 128 are not used. */
/*
 * this position keeps only an owner's lowest-hop lane toward a peer that has not said it keeps its
 * receive ring (keep_one): a second ring pair is safe to ask for by default on it
 */
#define RDMANY_TB_FEAT_KEEP_ONE  4u
/* the method RDMANY_TB_METHOD_OBJ_EVENT (asynchronous events of queue pairs and shared receive queues) and shared
 * receive queues exist: every module of this interface sets it */
#define RDMANY_TB_FEAT_OBJ_EVENT 8u

#define RDMANY_TB_POS_PRESENT    1u        /* a host is cabled at this position */
#define RDMANY_TB_POS_KEEP_PATHS 2u        /* policy: a lane outlives its owner */
#define RDMANY_TB_POS_SEND_FIRST 4u        /* policy: this end may send a lane's first frame */
#define RDMANY_TB_POS_SOFT       8u        /* a software cable */
#define RDMANY_TB_POS_STUCK      16u       /* the host interface has stopped sending: port DOWN, no new
                                            * lane until the reset recipe (in the kernel log) */

/* ---- the command method ------------------------------------------------------------- */

/* uverbs ioctl identifiers: a driver's own start at 1 << UVERBS_ID_NS_SHIFT (12). */
enum rdmany_tb_methods {
	RDMANY_TB_METHOD_CMD = (1U << 12),
	/* Put one event on the completion channel of a completion queue of the caller's (if it has one).
	 * The queue lives in the process, which alone knows when there is a reason to poll it. */
	RDMANY_TB_METHOD_CQ_EVENT,
	/* Raise one asynchronous event of a queue pair or a shared receive queue of the caller's, on the context's
	 * asynchronous descriptor: the queue pair or queue lives in the process, which alone sees the event happen.
	 * The kernel checks what it may say (see the module, rtb_obj_event). */
	RDMANY_TB_METHOD_OBJ_EVENT,
};

enum rdmany_tb_cmd_attrs {
	RDMANY_TB_ATTR_CMD_IN = (1U << 12),    /* struct rdmany_tb_cmd_hdr, then the command's own structure */
	RDMANY_TB_ATTR_CMD_OUT,                /* the command's response, if it has one */
};

enum rdmany_tb_cq_event_attrs {
	RDMANY_TB_ATTR_CQ_EVENT_CQ = (1U << 12),    /* the completion queue's handle */
};

enum rdmany_tb_obj_event_attrs {
	RDMANY_TB_ATTR_OBJ_EVENT_QP = (1U << 12),   /* the queue pair's handle, or */
	RDMANY_TB_ATTR_OBJ_EVENT_SRQ,               /* the shared receive queue's handle: exactly one of the two */
	RDMANY_TB_ATTR_OBJ_EVENT_TYPE,              /* __u32: the event (enum ib_event_type / ibv_event_type) */
};

enum rdmany_tb_cmd {
	RDMANY_TB_CMD_CLAIM = 1,
	RDMANY_TB_CMD_START,
	RDMANY_TB_CMD_PATHS,
	RDMANY_TB_CMD_HEARD,
	RDMANY_TB_CMD_UNLOCK,
	RDMANY_TB_CMD_POST,
	RDMANY_TB_CMD_POST_MEM,
	RDMANY_TB_CMD_KICK,
	RDMANY_TB_CMD_TOUCH,
	RDMANY_TB_CMD_INFO,
	RDMANY_TB_CMD_RELEASE,
	RDMANY_TB_CMD_MR_SEGS,
	RDMANY_TB_CMD_TEARDOWN,                /* root: tear a parked lane down, pending frames or not */
	/* The verbs program's commands (2026-11-30) follow, each appended after the last, never between. */
	RDMANY_TB_CMD_UD_COUNTS,               /* the context's datagram counts (struct rdmany_tb_ud_counts) */
};

struct rdmany_tb_cmd_hdr {
	__u32 cmd;                  /* enum rdmany_tb_cmd */
	__u32 lane;                 /* the lane's handle (0 for CLAIM and MR_SEGS) */
};

/*
 * Datagrams live in the process (the engine's design notes, on datagrams), which alone sees them sent, received and
 * dropped. RDMANY_TB_CMD_UD_COUNTS (lane 0): this context's counts as the provider has them now, absolute and never
 * decreasing; the module adds what grew since the context's last report to the device's sums, which its port shows
 * as hw_counters (ud_tx and the others below, in this order) and as qkey_viol_cntr. A module before it answers
 * EOPNOTSUPP, and the provider stops reporting.
 */
enum {
	RDMANY_TB_UD_TX,                       /* datagrams handed to the link (or delivered inside the process) */
	RDMANY_TB_UD_TX_DROP,                  /* not sent: longer than the MTU, toward a peer gone or never there */
	RDMANY_TB_UD_RX,                       /* delivered into a posted receive */
	RDMANY_TB_UD_RX_DROP_NO_RECV,          /* no receive posted */
	RDMANY_TB_UD_RX_DROP_QKEY,             /* another QKey */
	RDMANY_TB_UD_RX_DROP_NO_QP,            /* a queue pair number the process does not have */
	RDMANY_TB_UD_RX_DROP_OTHER,            /* a queue pair not ready to receive, a receive too short */
	RDMANY_TB_UD_NCOUNTS
};

struct rdmany_tb_ud_counts {
	struct rdmany_tb_cmd_hdr hdr;          /* lane 0 */
	__aligned_u64 count[RDMANY_TB_UD_NCOUNTS];
};

/* mmap keys of one lane: offsets for mmap() on the command descriptor. */
struct rdmany_tb_lane_keys {
	__aligned_u64 status;       /* one page, read-only */
	__aligned_u64 tx_desc;      /* ring_size * 16 bytes rounded up to pages */
	__aligned_u64 rx_desc;
	__aligned_u64 tx_regs;      /* one page */
	__aligned_u64 rx_regs;
	__aligned_u64 tx_buf[RDMANY_TB_MAX_CHUNKS];   /* chunk_bytes each */
	__aligned_u64 rx_buf[RDMANY_TB_MAX_CHUNKS];
};

struct rdmany_tb_lane_info {
	__u32 lane;                 /* handle; never 0 */
	__u32 state;
	__u32 ring_size;
	__u32 e2e;
	__u32 hop_out;
	__u32 hop_in;
	__u32 tx_ring;              /* ring numbers at the host interface */
	__u32 rx_ring;
	__u32 tx_reg_off;           /* byte offset of the ring's 16-byte register block in its page */
	__u32 rx_reg_off;
	__u32 chunk_bytes;
	__u32 tx_chunks;
	__u32 rx_chunks;
	__u32 unlock;
	__u32 adopted;              /* 1: the lane was left by a previous owner, rings and paths as they were */
	__u32 tx_pending;           /* transmit descriptors the controller still holds */
	__u32 reason;
	__u32 page_size;
	/* ring indexes as the kernel holds them: where a provider that takes the rings over continues */
	__u32 tx_head;
	__u32 tx_tail;
	__u32 rx_head;
	__u32 rx_tail;
	__aligned_u64 tx_dma[RDMANY_TB_MAX_CHUNKS];   /* device address of each chunk (levels 1 and 2) */
	__aligned_u64 rx_dma[RDMANY_TB_MAX_CHUNKS];
	struct rdmany_tb_lane_keys keys;
};

struct rdmany_tb_claim {
	struct rdmany_tb_cmd_hdr hdr;
	__u32 ring_size;            /* 0: default. 16 to 4096 */
	__u32 e2e;                  /* bit 0 transmit ring, bit 1 receive ring */
	__u32 hop_out;              /* 0: default */
	__u32 hop_in;               /* 0: default */
	__u32 tx_bytes;             /* 0: default. A multiple of chunk_bytes */
	__u32 rx_bytes;             /* 0: ring_size frames rounded up to chunks */
	__u32 chunk_bytes;          /* 0: default. A power of two, 64 KiB to 4 MiB */
	__u32 flags;                /* 0 */
};
/* response of CLAIM, INFO, HEARD and UNLOCK: struct rdmany_tb_lane_info */

#define RDMANY_TB_RING_TX 0u
#define RDMANY_TB_RING_RX 1u

/* Transmit descriptors need not each have a buffer slot of their own (the transmit buffer may hold
 * fewer slots than the ring has descriptors): a process that posts a slot again while a frame from
 * it is still pending damages only its own frames. */
struct rdmany_tb_post_entry {
	__u32 slot;                 /* 4 KiB slot of the transmit or the receive buffer */
	__u32 word;                 /* transmit: RDMANY_TB_D_USER_MASK bits; receive: 0 */
};

struct rdmany_tb_post {
	struct rdmany_tb_cmd_hdr hdr;
	__u32 ring;
	__u32 count;                /* 1 to RDMANY_TB_POST_MAX; all are written, or none (EAGAIN) */
	struct rdmany_tb_post_entry e[RDMANY_TB_POST_MAX];
};

struct rdmany_tb_post_mem_entry {
	__u32 lkey;                 /* a region registered through the standard call */
	__u32 word;
	__aligned_u64 offset;       /* into the region; a multiple of 4 */
};

struct rdmany_tb_post_mem {
	struct rdmany_tb_cmd_hdr hdr;
	__u32 ring;
	__u32 count;
	struct rdmany_tb_post_mem_entry e[RDMANY_TB_POST_MAX];
};

struct rdmany_tb_kick {
	struct rdmany_tb_cmd_hdr hdr;
	__u32 ring;
	__u32 index;
};

#define RDMANY_TB_TOUCH_WRITE 0u
#define RDMANY_TB_TOUCH_READ  1u

struct rdmany_tb_touch {
	struct rdmany_tb_cmd_hdr hdr;
	__u32 what;
	__u32 reserved;
};

/* UNLOCK: statements by the caller, as keys. DESC: "I write descriptor
 * addresses myself and check each one". REGS: "I write a ring's register
 * page only as aligned 32-bit stores to the index word of my own ring". */
#define RDMANY_TB_UNLOCK_DESC   0x524459444553431ull
#define RDMANY_TB_UNLOCK_REGS   0x524459524547332ull
#define RDMANY_TB_UNLOCKED_DESC 1u
#define RDMANY_TB_UNLOCKED_REGS 2u

struct rdmany_tb_unlock {
	struct rdmany_tb_cmd_hdr hdr;
	__aligned_u64 key;
};

struct rdmany_tb_lane_cmd {            /* START, PATHS, INFO, RELEASE */
	struct rdmany_tb_cmd_hdr hdr;
};

/*
 * HEARD with what the peer's hello said, asked once the hello was answered (and again for the
 * peer's next process). A shorter command is refused (EINVAL).
 */
struct rdmany_tb_heard {
	struct rdmany_tb_cmd_hdr hdr;
	__u32 peer;                 /* RDMANY_TB_PEER_*; bits unknown to the module are ignored */
	__u32 reserved;             /* 0 */
};

/*
 * The peer keeps its receive ring across its processes: a lane it leaves is kept, and its next
 * process takes it as it is, end-to-end credit count included. 0: it makes its receive ring anew
 * for each process. The module keeps the last word per lane, across the lane's adoption, until
 * the peer's host goes; at the adoption of a kept lane it enables the transmit ring anew only
 * toward a peer that did not say this (the module's restart_tx).
 */
#define RDMANY_TB_PEER_KEEPS_RX 1u

struct rdmany_tb_teardown {            /* a lane nobody owns, named by its wire hops; needs CAP_SYS_ADMIN */
	struct rdmany_tb_cmd_hdr hdr;
	__u32 hop_out;
	__u32 hop_in;
};

#define RDMANY_TB_SEG_MAX 32u

struct rdmany_tb_mr_segs {
	struct rdmany_tb_cmd_hdr hdr;
	__u32 lkey;
	__u32 first;                /* first contiguous range wanted */
};

struct rdmany_tb_mr_segs_resp {
	__u32 total;                /* contiguous ranges of device addresses of the region */
	__u32 count;                /* returned here */
	__u32 iommu;
	__u32 kind;                 /* RDMANY_TB_MEM_* */
	__aligned_u64 dma[RDMANY_TB_SEG_MAX];
	__aligned_u64 len[RDMANY_TB_SEG_MAX];
};

#define RDMANY_TB_MEM_PAGES    1u          /* pinned pages of host memory */
#define RDMANY_TB_MEM_NO_PAGES 2u          /* a device's own memory (a dma-buf with no pages behind it) */

/* driver-specific parts of the standard commands */
struct rdmany_tb_create_qp {
	__u32 qpn;                  /* 0: the kernel chooses, generation and index (RDMANY_TB_QPN_INDEX_BITS); a
				     * number the provider proposes is refused (EINVAL) */
	__u32 reserved;
};

struct rdmany_tb_create_qp_resp {
	__u32 qpn;
	__u32 max_inline;
};

#endif /* RDMANY_TB_ABI_H */
