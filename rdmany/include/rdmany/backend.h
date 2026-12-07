/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * backend.h - what the rdma-anywhere transport needs from a back end.
 *
 * The transport is written for one primitive: stores into a window of the
 * peer's memory, beside a control page of 32-bit registers that says which
 * peers are present and where their receive areas are. One opened instance
 * of that primitive is one struct rdmany_ep. A back end opens it, maps ranges
 * of its window for stores, maps receive memory and gives 32-bit access to
 * the control page.
 *
 * Back ends: the shared-memory simulation (backend_sim.c), and the window
 * emulated over a frame link (backend_link.c) on the simulated cable, on the
 * Thunderbolt link of each host, on routed links and on lanes.
 */
#ifndef RDMANY_BACKEND_H
#define RDMANY_BACKEND_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* RDMANY_SAN_NOINLINE: a function that a sanitizer witness of the suite names as the frame of its fault (tests/rdmany/engine/run.sh,
 * witness --sanitizer) keeps its own frame in a build with AddressSanitizer, whatever the compiler would inline: Apple's
 * clang inlined unsettled_progress into verbs_pass at -O1, and the report then named verbs_pass. In every other build,
 * the plain library and the suite's own copy alike, it is nothing. GCC says the sanitizer with __SANITIZE_ADDRESS__,
 * clang with __has_feature(address_sanitizer). */
#if defined(__SANITIZE_ADDRESS__)
#define RDMANY_SAN_NOINLINE __attribute__((noinline))
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define RDMANY_SAN_NOINLINE __attribute__((noinline))
#endif
#endif
#ifndef RDMANY_SAN_NOINLINE
#define RDMANY_SAN_NOINLINE
#endif

struct rdmany_link_ep;

#define RDMANY_CAP_CHOOSE_BUS   (1u << 0)  /* rx_alloc honours want_bus */
#define RDMANY_CAP_MAP_USER     (1u << 1)  /* rx_map_user exists */
#define RDMANY_CAP_OWN_STORES   (1u << 2)  /* stores go through the backend's wc_copy/fence/uc_store* */
#define RDMANY_CAP_MODELLED     RDMANY_CAP_OWN_STORES    /* the simulation's use of it */
#define RDMANY_CAP_ROTATE_RX    (1u << 3)  /* a message lands slower in memory the receiving core holds in its
					  * cache (Apple Silicon, measured): bounce extents walk the arena */
#define RDMANY_CAP_PROGRESS     (1u << 4)  /* what a peer wrote reaches this host's memory only when `progress` runs
					  * (a link served in software): the transport calls it before it looks */
#define RDMANY_CAP_RMA          (1u << 5)  /* one-sided operations (`rma`): the cable back ends */
#define RDMANY_CAP_ATOMIC       (1u << 6)  /* with RDMANY_CAP_RMA: atomics too (RDMANY_ATOMIC=0 at this end: not) */
#define RDMANY_CAP_DGRAM        (1u << 7)  /* datagrams (dgram_send, dgram_state; the engine's design notes, section 24): a
					  * cable's link, unless RDMANY_UD=0 */

#define RDMANY_SPEC_MAX         64

/*
 * A datagram, as a datagram queue pair's send gives it and its receive takes it (the engine's design notes, section 24).
 * The 64 bytes are what a cable carries after a TB_OP_DGRAM operation header (rdmany/wire.h), in this order,
 * little-endian, except `imm`, which travels as the application posted it (network order).
 */
struct rdmany_dgram {
	uint32_t dst_qpn;          /* 24 bits; 0xFFFFFF: a multicast group, named by dgid */
	uint32_t src_qpn;
	uint32_t qkey;             /* as the sender resolved it (bit 31 of the request's QKey taken care of) */
	uint16_t slid;             /* the sender's port LID */
	uint8_t sl;
	uint8_t flags;             /* RDMANY_DG_* */
	uint32_t imm;
	uint32_t flow_tclass;      /* flow label (20 bits) | traffic class << 20 */
	uint8_t hop_limit;
	uint8_t hops;              /* receive: relays passed (the routing header's), written 0 */
	uint8_t rsvd[2];
	uint32_t rsvd2;
	uint8_t sgid[16];          /* RDMANY_DG_GRH: the sender's GID */
	uint8_t dgid[16];          /* RDMANY_DG_GRH: the address it sent to */
};
#define RDMANY_DG_GRH           1u  /* the sender's address handle had a GRH: the receive's 40 bytes are written */
#define RDMANY_DG_IMM           2u
#define RDMANY_DG_SOLICITED     4u

/* A piece of a datagram's payload, as the sender's scatter list gives it. */
struct rdmany_seg {
	const void *base;
	size_t len;
};

/* What dgram_state says of a link. */
#define RDMANY_DGS_COMING       0  /* not established yet (the hello exchange has not completed since the link opened) */
#define RDMANY_DGS_UP           1  /* established, and the peer takes datagrams */
#define RDMANY_DGS_NOT_TAKEN    2  /* established, and the peer's hello lacks TB_F_DGRAM */
#define RDMANY_DGS_LEFT         3  /* the peer that was there departed (its goodbye, or taken for lost); none since */
#define RDMANY_DGS_DEAD         4  /* the link was given up */

/* A datagram was received on `ep` (`len` bytes of payload, contiguous). Called under the link's lock by the
 * thread that applies its frames (the application's, or the link's helper): it takes leaf locks only. Set by the
 * verbs layer. */
extern void (*rdmany_dgram_rx_hook)(struct rdmany_link_ep *ep, const struct rdmany_dgram *h, const uint8_t *payload,
				 uint32_t len);
/* The peer of `ep` announced its GIDs (TB_OP_GIDANN). The same rules. NULL: they are not kept. */
extern void (*rdmany_gidann_rx_hook)(struct rdmany_link_ep *ep, unsigned int node, const uint8_t (*gids)[16],
				  unsigned int count);

struct rdmany_link_ep_info {
	char spec[RDMANY_SPEC_MAX];  /* backend address: 0000:22:00.0, sim port number */
	uint64_t bar_size;        /* bytes */
	uint32_t dma_page;        /* granularity of DMA mappings, bytes */
	uint32_t caps;            /* RDMANY_CAP_* */
};

/*
 * One-sided operations (the engine's design notes, section 22), for a back end with RDMANY_CAP_RMA. The verbs layer keeps
 * in the back end what a peer's requests are checked against, and asks it to send requests; the back end applies
 * the peer's requests, answers them, and keeps what the answers said for the verbs layer to read.
 */
struct rdmany_iov;

/* A key a peer may name: a region registered with a remote access flag. */
struct rdmany_rma_key {
	uint32_t key;
	uint32_t pd;            /* its protection domain (the engine's tag) */
	unsigned access;        /* RDMANY_RMA_A_* */
	uint8_t *va;            /* where `iova` is in this process */
	uint64_t iova;          /* the address the peer names its first byte by */
	uint64_t len;
};
#define RDMANY_RMA_A_WRITE      1u         /* IBV_ACCESS_REMOTE_WRITE */
#define RDMANY_RMA_A_READ       2u         /* IBV_ACCESS_REMOTE_READ */
#define RDMANY_RMA_A_ATOMIC     4u         /* IBV_ACCESS_REMOTE_ATOMIC */

/* A queue pair as its peer's requests see it. */
struct rdmany_rma_qp {
	uint32_t qpn, peer_qpn;
	uint32_t pd;
	unsigned access;        /* RDMANY_RMA_A_*: what its peer may do through it */
	unsigned max_dest_rd;   /* reads of its peer it serves at once */
	int rc;                 /* reliable connected (acknowledgements, reads) */
	int state;              /* RDMANY_RMA_QP_* */
};
#define RDMANY_RMA_QP_RTR       1
#define RDMANY_RMA_QP_RTS       2
#define RDMANY_RMA_QP_ERR       3

/* A request to send. */
struct rdmany_rma_req {
	int kind;               /* RDMANY_RMA_WRITE, RDMANY_RMA_READ, RDMANY_RMA_FADD, RDMANY_RMA_CSWAP */
	const struct rdmany_iov *iov;      /* a write's source, a read's or an atomic's destination */
	int niov;
	const uint32_t *lkeys;  /* a read's or an atomic's: the keys its destinations name, one per iov (forget), or NULL */
	uint64_t raddr;
	uint32_t rkey;
	uint32_t total;         /* bytes of the write or read */
	uint64_t rseq;          /* its number on its queue pair, from 1, never wrapping (the wire carries its low 32
				 * bits; the back end extends an answer's against the last one sent) */
	unsigned flags;         /* RDMANY_RMA_ACKREQ, RDMANY_RMA_IMM */
	uint64_t compare_add;   /* an atomic: the value added, or compared */
	uint64_t swap;          /* a compare and swap: the value stored if equal */
};
#define RDMANY_RMA_WRITE        1
#define RDMANY_RMA_READ         2
/* 3 is not used */
#define RDMANY_RMA_FADD         4          /* 8 bytes: total 8, one destination of 8 bytes for the value found */
#define RDMANY_RMA_CSWAP        5
#define RDMANY_RMA_ACKREQ       1u
#define RDMANY_RMA_IMM          2u         /* a write: a record with an immediate follows it on its channel (the transport's
					 * rdmany_chan_write_imm), whose length the responder takes from this write */

/* What the answers to a queue pair's requests said, and what became of it as a responder. Request numbers are 64-bit
 * and never wrap: compared as plain integers. */
struct rdmany_rma_state {
	uint64_t acked;         /* every request up to this one was applied by the peer (request numbers: 64 bits) */
	uint64_t done;          /* every read (or atomic) up to this one has its data here */
	uint64_t nak_rseq;      /* nak: the request refused */
	int nak;                /* 0, or the refusal: TB_RNAK_* (wire.h); every request before nak_rseq was applied */
	int refused;            /* this queue pair refused a request of its peer (TB_RNAK_*): it is in the error state */
};

struct rdmany_rma_ops {
	int (*key_add)(struct rdmany_link_ep *ep, const struct rdmany_rma_key *k);    /* 0, -ENOMEM, -EEXIST */
	/* nothing lands there once it returns 0; -EBUSY: this very thread is inside the back end (a signal handler) */
	int (*key_del)(struct rdmany_link_ep *ep, uint32_t key);
	int (*qp_set)(struct rdmany_link_ep *ep, const struct rdmany_rma_qp *q);      /* add or change; 0, -ENOMEM */
	void (*qp_del)(struct rdmany_link_ep *ep, uint32_t qpn);
	/* 0 sent; -EAGAIN not now; -EOPNOTSUPP the peer does not take one-sided operations (or atomics, for one);
	 * -EPIPE link down */
	int (*post)(struct rdmany_link_ep *ep, uint32_t qpn, uint32_t peer_qpn, const struct rdmany_rma_req *r);
	void (*state)(struct rdmany_link_ep *ep, uint32_t qpn, struct rdmany_rma_state *st);
	/* A record of queue pair `qpn`'s channel says "a write with immediate" (RDMANY_TAIL_WRITE): the oldest write with
	 * RDMANY_RMA_IMM the back end applied for that queue pair, whole, is taken, and its length goes to *len. `session`:
	 * the peer session the channel read when it came up (session, below); an entry applied under another one is
	 * taken and refused. 1 taken; 0 none; -1 the queue pair refused a request of its peer, or its peer's session
	 * ended; -2 an entry of another session. Anything but 1 ends the channel. Called by the queue pair's receiving
	 * channel only (its lock held), without the back end's lock. */
	int (*wimm_pop)(struct rdmany_link_ep *ep, uint32_t qpn, uint64_t session, uint32_t *len);
	/* The peer session the back end serves now (a hello's, never 0), or 0: none; over a loop link (a device's loop
	 * node) the hello is its own, and so is the session. Read by a channel when it writes its slot and again when it
	 * comes up, each time before it looks at anything of the peer's (its header, its slot: transport.c, chan_slow),
	 * so that it is never the session of a process later than the one the channel binds to; and before each
	 * placement or credit (chan_session_now). Optional: without it a channel reads 0, a session no entry is ever
	 * applied under, so that every write with immediate's record ends the channel, and nothing is tied to a
	 * session (such a back end has no rx_open). */
	uint64_t (*session)(struct rdmany_link_ep *ep);
	/* 1 the peer takes one-sided operations (its hello said so), 0 not, -1 not known yet */
	int (*peer_rma)(struct rdmany_link_ep *ep);
	/* the region of key lkey goes away: reads and atomics whose destination names it drop their data and fail */
	void (*forget)(struct rdmany_link_ep *ep, uint32_t lkey);
	/* a count that changes whenever a queue pair's state may have (a refusal made or heard): one load */
	unsigned (*events)(struct rdmany_link_ep *ep);
	/* The transport read the peer's header in this end's receive area as closed: the peer's process ended in order,
	 * or is ending, though the link may hold its session until the next process's hello (no process says goodbye at
	 * exit). Under the back end's own lock, the header is read again; unless it still reads closed with its magic
	 * intact (a hello taken since voids it), nothing is done. Else every queue pair entry that has a session is
	 * refused as at the session's end (its peer's requests refused, its writes with immediate cleared, the one-sided
	 * requests waiting on it failed by the verbs layer), and entries made until the next session is established take
	 * none (they are adopted then). Nothing of the stream being read is touched: the session's full end comes with
	 * the next hello. Called by the transport only, under its node lock, once per closed header. Optional. */
	void (*peer_closed)(struct rdmany_link_ep *ep);
};

/* What a link that sends again what was lost (backend_link.c, stage R2) counted since its endpoint opened (backend ops,
 * close_counts):
 *   sent     frames sent in its sequence, each counted once (under stage R2 every one is kept for a resend);
 *   resent   of those, frames sent again for a loss toward a live peer;
 *   losses   separate losses made good: each time the peer acknowledged all that this end had sent when the last
 *            round of a loss began, however many rounds the loss took.
 * The oldest unit sent alone toward a silent peer (a probe) is in none of them: it says nothing of the cable, it is no
 * first sending, and it starts no loss. */
struct rdmany_link_counts {
	uint64_t sent, resent, losses;
};

struct rdmany_backend_ops {
	const char *name;
	/* Endpoints present on this host; returns their count (at most max). */
	int (*enumerate)(char specs[][RDMANY_SPEC_MAX], int max);
	/* Open one endpoint and hold it (and the bridges above it) in D0. */
	int (*open)(const char *spec, struct rdmany_link_ep **out);
	void (*close)(struct rdmany_link_ep *ep);

	/* Control page, BAR offset 0..0xFFF. Slow: answered by the manager. */
	int (*ctl_read32)(struct rdmany_link_ep *ep, uint32_t off, uint32_t *val);
	int (*ctl_write32)(struct rdmany_link_ep *ep, uint32_t off, uint32_t val);

	/* Map a BAR range. A page is mapped one way only (docs, section 2). */
	void *(*map_uc)(struct rdmany_link_ep *ep, uint64_t off, size_t len);
	void *(*map_wc)(struct rdmany_link_ep *ep, uint64_t off, size_t len);
	void (*unmap)(struct rdmany_link_ep *ep, void *va, size_t len);

	/* Library-owned receive memory, mapped for DMA by this endpoint. The
	 * bus address is aligned to align. want_bus (0 = any) is honoured only
	 * with RDMANY_CAP_CHOOSE_BUS. The memory comes back zeroed. */
	int (*rx_alloc)(struct rdmany_link_ep *ep, size_t len, size_t align, uint64_t want_bus,
			void **va, uint64_t *bus);
	void (*rx_free)(struct rdmany_link_ep *ep, void *va, size_t len, uint64_t bus);

	/* RDMANY_CAP_MAP_USER: map caller memory (whole pages) for DMA at bus. */
	int (*rx_map_user)(struct rdmany_link_ep *ep, void *va, size_t len, uint64_t bus);
	int (*rx_unmap_user)(struct rdmany_link_ep *ep, void *va, size_t len, uint64_t bus);
	/* Optional, with RDMANY_CAP_MAP_USER, both or neither: the places the peer may write in caller memory.
	 * rx_open: the transport is about to offer the peer [bus, bus + len), inside caller memory mapped with
	 * rx_map_user, as the place of one message (a credit of direct placement), for the binding whose peer
	 * session is `session` (rdmany_rma_ops.session, as the channel read it: rdmany_tx_session says more). A backend
	 * that applies its peer's writes itself (backend_link.c, a cable) lets the peer it has now write there until
	 * rx_close with *handle, and nothing else of that memory; and only if `session` is that peer's session now,
	 * checked under the lock its peer's writes are applied under: a binding whose peer's process was replaced
	 * since never opens a place to the next one. 0 with *handle set (never 0); -ESTALE `session` is 0 or not
	 * the peer's now: the transport places nothing for that receive (the channel's next look ends it); another
	 * negative errno: the transport places the message elsewhere (the bounce arena).
	 * rx_close: that receive is done (its message arrived, it was flushed, its channel closed or died): the
	 * place closes, and a write under way into it stops landing. A handle the backend has let go already (its
	 * mapping went, or the peer's process changed) is ignored.
	 * Absent (the card, whose window is hardware): nothing is checked. */
	int (*rx_open)(struct rdmany_link_ep *ep, uint64_t bus, size_t len, uint64_t session, uint64_t *handle);
	void (*rx_close)(struct rdmany_link_ep *ep, uint64_t handle);
	/* Optional: the parts of a receive area (rx_alloc) the peer may write. A backend that applies its peer's
	 * writes itself (backend_link.c, a cable) starts each area with none, refuses (drops and counts) a write
	 * that touches a page of RDMANY_PAGE_SIZE bytes not allowed yet, and allows [va, va + len), whole pages
	 * inside the area, from this call on until the area is freed. The transport allows the header page and
	 * the bounce arena at once, and each page of the table when it backs it for a binding (its bit): a peer
	 * cannot make this host back or lock the whole table by writing it. raw: raw stores may land there too
	 * (whole frames, which a link may place straight into memory registered with it: zero copy); such a part
	 * runs to the end of the area (the bounce arena). A raw store anywhere else in the area is refused, and
	 * nothing of the area below the lowest raw part is ever registered with the link. Absent (the card, whose
	 * window is hardware; the simulation's shared memory): every byte of the area may be written. */
	void (*rx_allow)(struct rdmany_link_ep *ep, void *va, size_t len, int raw);
	/* Optional: the address of a count the backend raises, then fences, before it clears the receive area at a
	 * new process of its peer (backend_link.c, tb_clear_area: what the earlier process wrote, its payloads in the
	 * bounce arena and its slots in the table, is zeroed before any write of the new one lands). A copy out of
	 * the area that read the count before it and again after it (an acquire fence between), finding it
	 * unchanged, holds what the earlier process wrote (transport.c, chan_consume). Absent: the area is never
	 * cleared (the card, the simulation's shared memory). One peer per endpoint. */
	const uint64_t *(*rx_clears)(struct rdmany_link_ep *ep);

	/* RDMANY_CAP_OWN_STORES only: the simulation's model of the path, or a
	 * host whose device mappings need particular store instructions. */
	void (*wc_copy)(struct rdmany_link_ep *ep, void *dst, const void *src, size_t n);
	void (*fence)(struct rdmany_link_ep *ep);
	void (*uc_store64)(struct rdmany_link_ep *ep, void *dst, uint64_t v);
	void (*uc_store32)(struct rdmany_link_ep *ep, void *dst, uint32_t v);

	/* RDMANY_CAP_PROGRESS only: bring this host's memory up to date with what
	 * the peers have sent and, with commit, let the stores made so far
	 * leave (such a backend may hold stores back until then, or until a
	 * moment of its own). Safe from several threads. */
	void (*progress)(struct rdmany_link_ep *ep, int commit);

	/* Optional: sending straight from caller memory. The caller of these
	 * (the verbs layer) holds a send's completion back until tx_done.
	 * mem_note, add 1: the stores the calling thread makes from now until
	 * its tx_mark come from [va, va + len), a registered region that stays
	 * unchanged until tx_done says so: the backend may hand the memory
	 * itself to its link instead of copying. add 0: the region is going
	 * away. Cheap when nothing is to be done.
	 * tx_mark: ends that; returns a mark when frames were queued straight
	 * from the caller's memory, 0 when everything was copied.
	 * tx_done: 1 once everything before `mark` has left this host, 0 not
	 * yet, a negative errno when it never will (link or peer gone). */
	void (*mem_note)(struct rdmany_link_ep *ep, void *va, size_t len, int add);
	uint64_t (*tx_mark)(struct rdmany_link_ep *ep);
	int (*tx_done)(struct rdmany_link_ep *ep, uint64_t mark);

	/* RDMANY_CAP_RMA only */
	const struct rdmany_rma_ops *rma;
	/* RDMANY_CAP_DGRAM only (the engine's design notes, section 24). dgram_send: one datagram toward the link's peer,
	 * never waiting. 0: queued in the burst under construction (it leaves at the next commit); -EAGAIN: not now
	 * (the link is not established yet, or the peer's window is full), nothing queued; -EOPNOTSUPP: the peer does
	 * not take datagrams (its hello lacks TB_F_DGRAM); -ENOTCONN: the peer departed; -EPIPE: the link was given
	 * up; -EMSGSIZE: more than TB_DGRAM_MAX bytes. dgram_state: RDMANY_DGS_*. */
	int (*dgram_send)(struct rdmany_link_ep *ep, const struct rdmany_dgram *h, const struct rdmany_seg *seg, int nseg);
	int (*dgram_state)(struct rdmany_link_ep *ep);
	/* Optional: a link that sends again what was lost (backend_link.c, stage R2). How many times, since the
	 * endpoint opened, one unit of frames that carried stores of the channel `owner` (rdmany_tx_owner: its queue
	 * pair's index) was reported lost more than `retries` times in a row (retries 0 to 7; larger counts as 7);
	 * owner 0: any unit. Monotonic. Counted per index modulo 64 (backend_link.c, TB_R2_OWNERS): with more than 64
	 * queue pairs on a link, two whose indices agree modulo 64 share their counts. A reliable queue pair compares it with its value when it sent a message not yet taken: a
	 * larger one means that a unit that carried its messages needed more resends than its retry count allows.
	 * A unit of another queue pair's that its message waits behind does not count: that one fails, not this. */
	uint32_t (*link_over)(struct rdmany_link_ep *ep, unsigned retries, unsigned owner);
	/* Optional: a link that sends again what was lost (backend_link.c, stage R2): its counts since the endpoint opened
	 * (struct rdmany_link_counts, below). close_counts names where the endpoint's close writes them at its very end (its
	 * drain and its last frames counted), the close that follows on the same thread. */
	void (*close_counts)(struct rdmany_link_ep *ep, struct rdmany_link_counts *c);
	/* Optional: 1 when a thread of the back end's own serves this endpoint while nobody calls (a cable link's
	 * helper, backend_link.c), and runs the verbs layer's pass for it; 0 or absent: nobody does. */
	int (*helped)(struct rdmany_link_ep *ep);
};

/* The endpoint whose link helper's pass the calling thread is in (backend_link.c, tb_pass_hooks: set around the glue's
 * and the verbs layer's hooks), NULL anywhere else. A pass does the verbs layer's work for its own link's queue pairs
 * only, and leaves another link's that has a helper of its own to that helper (verbs_front.c, pass_skips): a send runs
 * until the peer's window took the whole message, so a helper that ran another link's send stopped serving its own
 * link for as long, and two processes that did it crosswise waited for each other (helper-own-link). */
extern __thread struct rdmany_link_ep *rdmany_pass_link;

/* 1 on the thread that runs the transport's walk at exit (transport.c, nodes_detach_at_exit), 0 anywhere else. What a
 * back end does for it there is a courtesy (the peer learns this end is closing, which its keep-alive finds anyway):
 * it never blocks. Every lock is tried for a bound (backend_link.c, TB_EXIT_LOCK_MS); a link whose lock cannot be had
 * is left as it is. */
extern __thread int rdmany_at_exit;

/* The channel whose message the calling thread is storing into the window now, named by its queue pair's index (at
 * least RDMANY_QPN_IDX_FIRST, 2), 0: none. The transport sets it around the stores of a send (rdmany_chan_send, a write
 * with immediate's write and record included); a backend that sends again what was lost notes
 * it on the units that carry those stores, for link_over. Thread-local: the stores of one send are one thread's,
 * and a store made otherwise (a credit, a word for the peer) belongs to no queue pair's losses. */
extern __thread unsigned rdmany_tx_owner;
/* The peer session the stores of the calling thread's send or credit were built for (the session of the channel's
 * binding, rdmany_rma_ops.session as the channel read it), 0: none. The transport sets it with rdmany_tx_owner around a
 * send, and alone around each credit it stores; a back end drops a store whose session is not its peer's now: the
 * rest of a send cut by the peer's process changing never lands in the next process's memory, even when the new
 * session was established while the send was under way, and a credit of a receive of the earlier binding never
 * reaches the next process (backend_link.c, tb_write). */
extern __thread uint64_t rdmany_tx_session;

struct rdmany_link_ep {
	const struct rdmany_backend_ops *ops;
	struct rdmany_link_ep_info info;
};

extern const struct rdmany_backend_ops rdmany_backend_shm;
extern const struct rdmany_backend_ops rdmany_backend_sim;     /* write window over a simulated frame link */
extern const struct rdmany_backend_ops rdmany_backend_sim_route;    /* the same over virtual links: several hosts, relays */
extern const struct rdmany_backend_ops rdmany_backend_sim_lanes;    /* the same over several simulated lanes as one link */
extern const struct rdmany_backend_ops rdmany_backend_tbloop;    /* the same over a loop link: a device toward itself */
extern const struct rdmany_backend_ops rdmany_backend_tbucsim;   /* the same over a simulated device's unreliable connected queue pairs */
extern const struct rdmany_backend_ops rdmany_backend_tbuc;      /* the same over a verbs device's (Apple's RDMA on macOS) */
#ifdef __linux__
extern const struct rdmany_backend_ops rdmany_backend_tb;        /* write window over a Thunderbolt cable (rdmany_tb module) */
extern const struct rdmany_backend_ops rdmany_backend_tb_route;       /* the same over virtual links: several hosts and relays */
extern const struct rdmany_backend_ops rdmany_backend_tb_lanes;       /* the same over the ring pairs of a cable (or cables) as one link */
#endif
#ifdef __APPLE__
extern const struct rdmany_backend_ops rdmany_backend_tb;        /* write window over a Thunderbolt cable (rdmany_tb extension) */
extern const struct rdmany_backend_ops rdmany_backend_tb_route;       /* the same over virtual links: several Macs and relays */
extern const struct rdmany_backend_ops rdmany_backend_tb_lanes;       /* the same over the two ring pairs of a cable as one link */
#endif

/* The backend named by RDMANY_BACKEND ("shm", "sim", "sim-route", "sim-lanes",
 * "tb", "tb-route", "tb-lanes"); by default the simulation when RDMANY_SIM is set, else
 * "tb", the cable. */
const struct rdmany_backend_ops *rdmany_backend_default(void);

/* ---- stores through a window ------------------------------------------- */

static inline void rdmany_arch_fence(void)
{
#if defined(__x86_64__) || defined(__i386__)
	_mm_sfence();
#elif defined(__aarch64__)
	__asm__ volatile("dsb st" ::: "memory");
#else
	__sync_synchronize();
#endif
}

static inline void rdmany_arch_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
	_mm_pause();
#elif defined(__aarch64__)
	__asm__ volatile("isb");
#endif
}

/* Payload copy into a write-combining mapping. */
static inline void rdmany_wc_copy(struct rdmany_link_ep *ep, void *dst, const void *src, size_t n)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_MODELLED, 0))
		ep->ops->wc_copy(ep, dst, src, n);
	else
		memcpy(dst, src, n);
}

/* Drain the write-combining buffers: what was copied is ordered before the
 * next uncached store. */
static inline void rdmany_fence(struct rdmany_link_ep *ep)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_MODELLED, 0))
		ep->ops->fence(ep);
	else
		rdmany_arch_fence();
}

/* One 64-bit store through an uncached mapping: one packet on the wire. */
static inline void rdmany_uc_store64(struct rdmany_link_ep *ep, void *dst, uint64_t v)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_MODELLED, 0))
		ep->ops->uc_store64(ep, dst, v);
	else
		*(volatile uint64_t *)dst = v;
}

static inline void rdmany_uc_store32(struct rdmany_link_ep *ep, void *dst, uint32_t v)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_MODELLED, 0))
		ep->ops->uc_store32(ep, dst, v);
	else
		*(volatile uint32_t *)dst = v;
}

/* Before a look at memory a peer writes: nothing on a host where a device
 * writes it. */
static inline void rdmany_progress(struct rdmany_link_ep *ep, int commit)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_PROGRESS, 0))
		ep->ops->progress(ep, commit);
}

/* Read of this host's own memory that a peer writes by DMA. Acquire: what the peer wrote before this word (a
 * record's payload, a credit's extent, a header's fields) is seen once the word is, and what this thread does
 * after it (copying the payload out, writing into the extent) is not moved before it.
 * On a cable the "DMA" is a thread of this process: the link's helper thread, or another application thread whose
 * progress call won the backend's lock (backend_link.c: tb_apply copies the data, then stores the record or credit
 * with release order). A relaxed load did not pair with that store: on arm64 (every Mac) the payload's loads could
 * be satisfied before the record's, and a message whose record was seen could be read with bytes of the message
 * before it; in C11 terms the payload read raced with the copy (ThreadSanitizer reported it). On x86-64 an acquire
 * load is the plain MOV it was. On arm64 it is LDAR, or LDAPR where the target has RCpc (Apple's cores do), which
 * orders the later loads after it and costs little on a poll that finds nothing. */
static inline uint64_t rdmany_load64(const void *p)
{
	return __atomic_load_n((const uint64_t *)p, __ATOMIC_ACQUIRE);
}

static inline uint32_t rdmany_load32(const void *p)
{
	return __atomic_load_n((const uint32_t *)p, __ATOMIC_ACQUIRE);
}

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_BACKEND_H */
