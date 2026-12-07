// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * backend_link.c - the rdma-anywhere write window emulated over a frame link: two
 * hosts joined by a cable (Thunderbolt host to host), no switch, no manager.
 *
 * The transport (transport.c) is written for the card's primitive: stores into
 * a window land in memory the peer registered, nothing else. A cable gives an
 * ordered stream of frames instead. This backend turns one into the other:
 *   - a store is not executed: it is queued as a write operation (window
 *     offset, bytes) in a burst of frames. The burst leaves when it is full,
 *     at the transport's next commit point (`progress` with commit: the start
 *     of a poll, a control page access), or within a millisecond by the
 *     helper thread. So the stores of one library call travel together: a
 *     credit, a payload and its record are one burst, a queue pair's set-up
 *     (250 stores) two frames;
 *   - the receiving side applies the operations, in order, to its receive
 *     area or to caller memory mapped at window offsets (direct placement),
 *     when the library is called (the transport calls `progress` before it
 *     looks at memory a peer writes) and otherwise from the helper thread,
 *     so that, as on the card, a peer's stores land whether the application
 *     is calling the library or not;
 *   - the control page is answered here: the peer is "present" once the two
 *     ends have exchanged hello frames, and its registration travels in them.
 * Everything above (records, credits, eager credits, sessions, queue pairs,
 * the 19 verbs calls) is the card's code, unchanged. the engine's design notes,
 * section 14.
 *
 * Wire format. A burst is one or more consecutive frames; its first 32 bytes
 * are a header. Bursts never interleave. All integers little-endian.
 *   header: magic "RDMT", kind, frame sequence of the burst's first frame,
 *           acknowledgement (frames of the peer consumed so far), length of
 *           the burst in bytes, low half of the sender's session
 *   HELLO   session, the peer's session as known (0: none), port, log2 of
 *           the registered receive area (0: none), receive window in frames
 *   OPS     write operations: {type 1, length, window offset} then the data,
 *           padded to 16 bytes
 *           {type 2, length, window offset} as the last operation of a
 *           burst: the data follows as raw frames, with no header of any
 *           kind (frames of 4 KiB, the last one shorter). Nothing else is
 *           sent until the last of them has been handed to the link.
 *   ACK     nothing more (the header's acknowledgement is the message)
 *   BYE     the sender closes
 * Flow control: a sender keeps (frames sent - frames acknowledged) within the
 * peer's receive window, because a link's receive slots are reused in a ring
 * (link.h). A sender that waits for room applies incoming frames meanwhile,
 * so two ends sending large messages at once do not block each other.
 * Loss: after the hello exchange every header's sequence must be the next
 * expected one; anything else ends the link (the peer then reads as absent
 * and the transport fails its queue pairs). That is stage R1, and what holds
 * toward a peer that does not announce stage R2.
 * Departure: on a link whose position may not send first (link.h,
 * RDMANY_LINK_CAP_NO_SEND_FIRST: an AMD host router's), nothing is sent toward a peer
 * after its BYE, or once it is taken for lost, until a hello is heard: the
 * peer's next process speaks first (lb_quiet, lb_rx).
 * (Stage R2 does not apply then: there is no established peer to send again
 * to.)
 *
 * Reliable link, stage R2 (lb_r2_*): between two ends whose hellos both carry
 * RDMANY_WIRE_F_RESEND, over links that can (RDMANY_LINK_CAP_R2), a lost or damaged frame costs
 * a resend, not the link. Go-back-N over the burst sequence:
 *   - the sender keeps every unit it sends in sequence (hellos, bursts,
 *     goodbyes) until the peer's acknowledgement passes it, and checks each
 *     but a hello (rdmany_wire_sum in the header). Acknowledgements and padding frames
 *     take no place in the sequence then (TBW_F_NOSEQ): what is kept and sent
 *     again is only what the transport wrote and the hellos;
 *   - the receiver takes a unit whole or not at all: its frames are gathered,
 *     its check verified, then its operations applied, so that nothing of a
 *     unit is ever applied twice or in part. A damaged frame (the link says
 *     so: rx_next, -EBADMSG), a unit beyond the next one, a frame that is no
 *     unit's first where one must begin, or a check that fails is a loss: the
 *     receiver asks the peer to send again from the first frame it lacks
 *     (TBW_F_NAK) and lets everything pass until a unit at or before that
 *     frame arrives and checks (units it already took are let pass again);
 *     the request is repeated every LB_R2_NAK_NS while it waits;
 *   - the sender, asked, sends again every unit from that frame on, in order;
 *     a unit it sent and that is not acknowledged after a time-out (doubling
 *     from RDMANY_LINK_R2_RTO_MS, at most LB_R2_RTO_MAX_NS) is sent again too:
 *     all of them while the peer is heard and asks for nothing (it did not
 *     see the loss: the last frames went), the first only, one at a time,
 *     while the peer is silent (a peer gone or stopped is the keep-alive's
 *     business: lb_silence);
 *   - each request or time-out that sends the oldest unit again counts one
 *     try against it, and the count starts over once the peer acknowledges
 *     past it. A reliable queue pair whose message was not taken when the
 *     count of a unit that carried its messages went beyond its retry count
 *     fails ("retry exceeded"; the queue pair's retry_cnt, 7 when 0 or not
 *     given: verbs_front.c), the link going on for the others, and a queue pair
 *     whose messages only wait behind that unit waiting with it (a unit knows
 *     whose messages it carries: rdmany_tx_owner, link_over); beyond
 *     RDMANY_LINK_R2_RETRIES the link itself is given
 *     up, and so it is when a receiver's requests go unanswered that many
 *     times while frames still arrive;
 *   - the timers run in the helper thread, and in the receive poll of a
 *     caller that waits (lb_r2_tick); a receiver acknowledges what it took
 *     within LB_R2_ACK_NS of the helper's next pass when nothing else carried
 *     the acknowledgement, at once after a resend;
 *   - in-flight frames are bounded by the store, RDMANY_LINK_R2_FRAMES, also
 *     toward a link that holds frames back itself. Toward one that does not,
 *     new frames fill half the peer's window, the other half being room for
 *     a round sent again on top of frames still unread in its ring, and a
 *     requested round waits until the peer has acknowledged more since the
 *     last one, or for the first time-out (lb_window, lb_r2_service).
 * Raw operations (zero copy) carry no header to check or count by, so an end
 * with RDMANY_LINK_ZC set does not announce stage R2.
 *
 *   RDMANY_LINK_R2=0            do not announce stage R2: stage R1 toward every peer, a frame lost or damaged
 *                              ends the link; =1 announce it (where the link can carry it); unset: by link
 *                              (LB_R2_DEFAULT): announced unless the link has RDMANY_LINK_CAP_R2_COSTS (a join of
 *                              cables, Apple's Thunderbolt 5 link: link.h). Either way it holds only where
 *                              both ends announce it. An end that set it to 1 and did not get it says so in a
 *                              line, at its open (its link cannot) or once the peer is known (the peer did not
 *                              announce it); under RDMANY_DEBUG a line at each peer says whether it holds and
 *                              why (lb_r2_settled)
 *   RDMANY_LINK_R2_RETRIES      tries of one unit before the link is given up (default 7)
 *   RDMANY_LINK_R2_FRAMES       frames kept for a resend (default 512, 64 to 4096)
 *   RDMANY_LINK_R2_RTO_MS       the first time-out (default 20)
 *   RDMANY_LINK_R2_NOCHECK=1    benchmarks only: units go without their check, and none is verified, toward
 *                              a peer that set it too (RDMANY_WIRE_F_NOCHECK in both hellos; otherwise the check
 *                              stays on, both ways); a line says so when it holds
 *
 * Zero copy (RDMANY_LINK_ZC, off by default). A raw operation is what lets a
 * link driver move a large store without a copy at either end, each end on
 * its own:
 *   - the sender hands the link the caller's memory itself (bit 1) when the
 *     verbs layer says, for this very send, that the store comes from a
 *     registered region which stays unchanged until told (`mem_note`,
 *     `tx_mark`, `tx_done`): the store returns as soon as the frames are
 *     queued and the verbs layer holds the send's completion back until
 *     they have left, the rule of every RDMA interface. A store made any
 *     other way is copied, as a store into the card's window is: the raw
 *     frames then go through the link's transmit slots (bit 4 asks for raw
 *     frames even then);
 *   - the receiver (bit 2) tells its driver, when it reads the operation,
 *     where the frames to come belong; the driver receives straight there
 *     every frame it can still steer (those for which it has not yet given
 *     the controller a buffer), and this backend copies the others as usual.
 * An end with zero copy on and a link that holds frames back by itself
 * (hardware flow control) says so in its hello; frames toward it are then not
 * counted against its window, which exists only for links that reuse receive
 * slots blindly.
 *
 * What a peer may write. Its writes land in this end's receive area (the
 * transport's rings and its bounce arena: that peer's own channels only) in
 * the pages the transport allowed (lb_rx_allow: the header page, the bounce
 * arena, and each page of the table once this end backed it for a binding, so
 * that a peer cannot make this host back and lock the whole table), and
 * in caller memory mapped for direct placement only inside the place of a
 * message open now: from the transport's credit of direct placement for it
 * (lb_rx_open, before the credit leaves, and only for a binding of the peer's
 * process now: its session) until that receive is done (the
 * message arrived, the receive was flushed, its channel closed or died:
 * lb_rx_close). A write, or a raw store, must lie whole inside one such
 * place. When the peer's process is no longer the peer (a hello of a new
 * session, its goodbye, its process found gone or silent, the link given up:
 * lb_peer_reset), every place opened to it is closed, under the lock and
 * before any write of a new session can land: at trust level 0 any user of the
 * peer's host may claim the lane next. Anything else is dropped and counted
 * (lb_stray). Nothing is ever read on a peer's behalf.
 *
 *   RDMANY_BACKEND=sim      the simulated link (link_sim.c)
 *   RDMANY_BACKEND=tb         macOS: the rdmany_tb kernel extension (tb_link_macos.c)
 *   RDMANY_BACKEND=sim-route     several hosts on simulated cables, a peer per (cable, host),
 *   RDMANY_BACKEND=tb-route        relayed by the hosts in between (link_route.c over the
 *                              simulated link, and over the kernel extension on macOS)
 *   RDMANY_LINK_KEEPALIVE_MS    keep-alive period on links that ask for one (routed
 *                              links; default 200; 0: none). The peer is taken for
 *                              lost after five periods without a frame from it, or
 *                              after RDMANY_LINK_KEEPALIVE_TIMEOUT_MS if set; the
 *                              link is kept for whoever answers next (lb_silence)
 *   RDMANY_LINK_KEEPALIVE_DIRECT  1: keep-alive on every link, not only routed ones
 *   RDMANY_LINK_WINDOW_LOG2     window size (default 30: 1 GiB of offset space, touched where written)
 *   RDMANY_LINK_STALL_MS        a sender gives the link up after this long
 *                              without room (default 30000; 0: never)
 *   RDMANY_LINK_EVENT_US        the helper's period while a glue says a completion queue is armed (someone sleeps
 *                              on its completion channel: rdmany_link_armed, glue.h): default 50; 0, or a value not
 *                              below RDMANY_TB_HELPER_US: the period stays the link's. The thread's timer slack is
 *                              1 us meanwhile (Linux), so that the short naps are as short as asked
 *   RDMANY_LINK_EVENT_HOLD_MS   how long the helper keeps that period after it last saw a queue armed (default 10):
 *                              a program that sleeps on its channel arms again right after each event, and must not
 *                              find the helper in a nap of the link's period meanwhile. On Linux an arm also cuts
 *                              such a nap short (rdmany_link_arm)
 *   RDMANY_TEST_SILENCE_KEEPS_PEER the suite's build only (RDMANY_TESTING), 1: a peer taken for lost after the
 *                              keep-alive's silence is said lost and nothing more (lb_silence): the queue pairs that
 *                              wait on it are left waiting, so that the suite sees lost-peer-alive fail
 *   RDMANY_TEST_NO_ARM_WAKE   the suite's build only (RDMANY_TESTING), 1: an arm wakes no helper in a nap of the
 *                              link's period (rdmany_link_arm makes no FUTEX_WAKE), so that the suite sees its
 *                              scenario of the wake fail
 *   RDMANY_TB_HELPER_US       period of the helper thread (default 1000;
 *                              0: no helper thread)
 *   RDMANY_LINK_ZC              bits: 1 send straight from caller memory, 2 receive
 *                              straight into caller memory, 4 send large
 *                              stores as raw frames even when they must be
 *                              copied (default 0: none)
 *   RDMANY_LINK_ZC_MIN          smallest store sent as a raw operation
 *                              (default 32768)
 *   RDMANY_LINK_PEER_WINDOW     tests only: the peer's receive window in frames,
 *                              whatever it announced (a large value takes this
 *                              backend's flow control away and leaves the
 *                              link's own, if it has one)
 *   RDMANY_LINK_HELPER_PIN      0: the helper thread runs on the system's default stack
 *                              and nothing is locked for it (default 1: see below)
 *   RDMANY_TEST_WIN_KEEP_PEER the suite's build only (RDMANY_TESTING, below), 1: what
 *                              was opened to the peer's process stays open to whoever
 *                              comes next (the session check off), so that the suite
 *                              sees its scenarios fail
 *   RDMANY_TEST_WIN_ANYWHERE  the same, 1: a write into caller memory mapped for
 *                              receives lands anywhere in the mapping, and one into
 *                              the receive area anywhere in it (the place checks off)
 *                              A library built any other way has neither switch: the
 *                              environment cannot take the protection away.
 *
 * The helper thread's memory. When the application does not call, the helper
 * alone keeps the link alive and applies the peer's writes; a page of its that
 * the system took away under memory pressure and is slow to give back can
 * make a healthy process read as gone to its peer (five seconds of silence
 * under the provider). So, unless RDMANY_LINK_HELPER_PIN=0, the helper runs on
 * a stack of this backend's own (LB_HELPER_STACK, a guard page below it),
 * locked in memory, and what a pass touches that this backend allocated is
 * locked too: the endpoint's structure and the padding frame, each on pages of
 * their own (so that unlocking them at close unlocks nothing else), and the
 * receive area page by page as it is touched (where the system can lock that
 * way: Linux). Best effort: a lock the system refuses (the locked-memory
 * limit, 8 MiB for an ordinary user by default) changes nothing but the
 * counts, printed with the closing statistics. Left alone: what the link
 * driver maps from the kernel (rings, buffers: pinned already), caller memory
 * mapped for direct placement (registered, so pinned), the link driver's own
 * structures and staging buffers (heap of rdmany_link_tb_*.c), the code, and the rest
 * of the process. Code pages cannot be chosen one by one; the provider's
 * RDMANY_LOCK_MEMORY=1 locks the whole process instead (mlockall).
 * The helper also measures itself: the longest time between two of its
 * passes, and the passes that came more than 100 ms and more than 1 s after
 * the one before (closing statistics; rdmany_debug_helper_stats in glue.h).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <immintrin.h>
#endif
#if defined(__linux__)
#include <limits.h>
#include <linux/futex.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

#include "rdmany/backend.h"
#include "rdmany/ctlpage.h"
#include "rdmany/glue.h"
#include "rdmany/link.h"
#include "rdmany/wire.h"
#include "rdmany/transport.h"          /* the header the transport keeps at the start of the area (lb_void_header) */

#define LB_RESERVE      8u               /* frames of the peer's window kept for hello and acknowledgement frames */
#define LB_HELLO_NS     20000000ull      /* hello period until the peer answers */
#define LB_HELLO_BLIND_NS 1000000000ull  /* the same, unasked, on a link that cannot say whether the last hello left (lb_rx) */
#define LB_HELLO_FAST   5u               /* there, the first hellos of a link's open or of a peer's departure at LB_HELLO_NS */
#define LB_RX_BUDGET    2048             /* frames applied per call */
#define LB_MAX_MAPS     256
#define LB_MAX_OPEN     1024u            /* places of messages open at once: 12 channels of the transport's 82 credits
                                          * (a known limit: docs, section 26) */
#define LB_OPEN_CHAINS  2048u            /* chains of open places by their first byte (lb_open_chain: 11 bits) */
#define LB_BUS_DEFAULT  0x8000000000ull

#define LB_HELPER_STACK (256u * 1024u)   /* the helper's own stack (its deepest path, a lost link's messages, needs a
					  * few tens of KiB) */
#define LB_LATE_NS      100000000ull     /* a pass of the helper later than this after the one before is late */
#define LB_VERY_LATE_NS 1000000000ull

#define LB_R2_DEFAULT   1                /* stage R2 announced when RDMANY_LINK_R2 is not set, unless the link has
					  * RDMANY_LINK_CAP_R2_COSTS (by link: the user's choice for 0.2), so that a frame lost or
					  * damaged is sent again instead of ending the link. Its cost on a Mac in ring
					  * mode, against stage R1: +0.15 us at 8 B, +0.66 us at 4 KiB, +6 us at 51,200 B,
					  * 1 % of the throughput at 1 MiB, where the link is the limit (about 4.7 GB/s
					  * on the extension's rings). Above about 5 GB/s stage R2 is the limit itself:
					  * on an M5 over Apple's Thunderbolt 5 link (one cable, ib_write_bw at 1 MiB),
					  * 8,577 MB/s without it, 6,147 with it and its check off, 5,301 with it: 72 us
					  * per MiB, 46 of them the copy kept for a resend and 26 the check.
					  * RDMANY_LINK_R2=0 keeps stage R1 (the engine's design notes, section 21);
					  * the one place that says so */
#define LB_R2_FRAMES    512u             /* frames kept for a resend (RDMANY_LINK_R2_FRAMES) */
#define LB_R2_RETRIES   7u               /* tries of one unit before the link is given up (RDMANY_LINK_R2_RETRIES) */
#define LB_R2_RTO_MS    20u              /* the first time-out (RDMANY_LINK_R2_RTO_MS) */
#define LB_R2_RTO_MAX_NS 640000000ull    /* the time-out doubles up to this */
#define LB_R2_NAK_NS    20000000ull      /* a request to send again is repeated this often while the receiver waits */
#define LB_R2_OWNERS    64u              /* the channels whose messages a unit carries (rdmany_tx_owner: a queue pair's index)
					  * are kept as a mask of their indices modulo this (lb_owner_bit): two queue pairs
					  * of a link whose indices agree modulo 64 share their counts (link_over) */
#define LB_R2_ROUND_FRAMES 64u           /* frames one pass of a round sends at most: the back end's lock is held by it */
#define LB_R2_DRAIN_UNITS 4u             /* at close, units one pass of a round sends at most (lb_r2_drain) */
#define LB_R2_DRAIN_NS  2000000000ull    /* at close, units not yet acknowledged are sent again for this long at most */
#define LB_R2_ACK_NS    10000000ull      /* what was taken and not acknowledged otherwise is, after this: well inside the
					  * sender's first time-out, and long after a peer that closes in order has sent its
					  * goodbye behind its last writes (an acknowledgement sent toward a peer that is
					  * leaving would stay in the link: lb_quiet) */

#define LB_ZC_TX        1u               /* RDMANY_LINK_ZC bits */
#define LB_ZC_RX        2u
#define LB_ZC_RAW       4u
#define LB_MAX_SRCS     32

struct lb_map {
	uint64_t bus;
	size_t len;
	uint8_t *va;
	int zc;                         /* registered with the link for receiving: 0 not tried, 1 yes, -1 refused */
};

struct lb_open {                        /* the place of one message the peer may write now (lb_rx_open) */
	uint64_t bus;
	uint8_t *va;                    /* its first byte in this process */
	uint32_t len;                   /* 0: the slot is free */
	uint32_t gen;                   /* uses of the slot so far: a handle names one of them */
	uint32_t next;                  /* the next slot of its chain, or of the free list, plus one; 0: none */
};

struct lb_src {                         /* caller memory that large stores come from (mem_note) */
	uint8_t *va;
	size_t len;
	int zc;                         /* registered with the link as a source: 0 not tried, 1 yes, -1 refused */
};

/* ---- one-sided operations: what the back end keeps (section "One-sided operations" below) -------------- */

#define LB_RMA_RD       16u              /* reads outstanding per queue pair, each way (the device's max_qp_rd_atom) */
#define LB_RMA_WIMM     RDMANY_RING_LEN     /* writes with immediate applied ahead of their records, per queue pair: at most
					  * the credits its channel has out (each record takes one) */
#define LB_RMA_RESP_QP  (LB_RMA_RD + 2)  /* responses queued per queue pair: its reads and atomics, and a refusal */
#define LB_AMD_INFLIGHT 32u             /* frames this end lets wait in its transmit path, at a position that may not
						  * send first (an AMD host router's), of what it sends at the peer's word: a
						  * peer that leaves with frames pending there wedges the router. Answers to
						  * the peer's reads and atomics are held to this much,
						  * the burst under construction counted (lb_rma_serve_read); so are stage R2's
						  * rounds of resends, which park that burst and count what is pending only
						  * (lb_r2_round, lb_r2_service) */
#define LB_RMA_SERVE_BUDGET (256u * 1024u)       /* bytes of read data one answer pass sends at most: the back end's
						  * lock is held by the pass, and a link whose flow control is the
						  * hardware's (lb_hwfc) never makes it wait for the peer's window */
#define LB_RMA_UC_REFUSALS 16u           /* an unreliable queue pair fails at this refusal of its peer's requests */
#define LB_RQP_PAGE     256u             /* the queue pair entries: two levels of 256, by the number's low 16 bits */
#define LB_RQP_PAGES    256u

struct lb_rkey {                        /* a key a peer may name */
	struct rdmany_rma_key k;
	uint32_t gen;                   /* the back end's count at its adding: a read served in pieces checks it */
};

struct lb_rread {                       /* requester: a read (or an atomic) awaiting its data */
	uint64_t rseq;                  /* its number (the requester's 64 bits; the wire carries the low 32) */
	uint32_t total, got;
	struct rdmany_iov iov[RDMANY_MAX_IOV];
	uint32_t lkeys[RDMANY_MAX_IOV];    /* the keys its destinations name (lb_rma_forget); 0: none */
	int niov;
	int lost;                       /* its destination went away (rdmany_rma_ops.forget): its data is dropped */
	int atomic;                     /* an atomic: its data is the value found (RDMANY_WIRE_RK_ARES), not read data */
};

struct lb_rwimm {                       /* responder: a write with immediate applied, whose record is to come */
	uint64_t session;               /* the peer session it was applied under */
	uint32_t len;                   /* the bytes applied: every segment of the request, each checked (req_done) */
};

struct lb_rqp {                         /* a queue pair of this link, both as a responder and as a requester */
	_Atomic uint32_t qpn;           /* 0: free. Read without the lock by `state` and `wimm_pop`, for their own queue
					 * pair, which cannot be freed under them (the verbs layer frees it) */
	uint32_t peer_qpn, pd;
	unsigned access, max_dest_rd;
	int rc, state;
	uint64_t session;               /* the peer session it serves; 0: the next one to be established (lb_rma_session) */
	/* responder */
	_Atomic int refused;            /* the refusal it answered with (RDMANY_WIRE_RNAK_*), or the session it served ended: it
					 * applies nothing more */
	uint32_t refused_rseq;          /* the request refused: the answers of those before it still leave (N1) */
	uint32_t next_rseq;             /* the next request number expected */
	int in_req;                     /* inside a request of several segments: its start, length, and bytes so far */
	uint32_t req_rseq, req_total, req_done;
	uint64_t req_raddr;
	uint32_t ack_rseq;
	int ack_owed;
	unsigned reads_in;              /* reads accepted, not yet served */
	unsigned uc_refused;            /* an unreliable queue pair: its peer's requests refused so far (LB_RMA_UC_REFUSALS) */
	int said;
	char hook_why[224];             /* a refusal's words for a glue's policy, told once its NAK has left (lb_rma_serve) */
	int hook_owed;
	/* The writes with immediate it applied whose records its channel has not taken yet (section "One-sided
	 * operations", "The record of a write with immediate"): the applier adds at wimm_head, under the lock; the
	 * receiving channel takes at wimm_tail, without it; a clear moves wimm_floor up to wimm_head, under the lock, and
	 * what lies below the floor is never taken. Room is what lies between wimm_tail and wimm_head: a clear frees none,
	 * so that no entry is written again while a take may be reading it */
	struct lb_rwimm wimm[LB_RMA_WIMM];
	_Atomic uint32_t wimm_head, wimm_tail, wimm_floor;
	/* requester */
	uint64_t sent_rseq;             /* the last request number sent: 64 bits, never wrapping, as the verbs layer counts
					 * them; an answer's 32 bits are extended against it (lb_rseq_ext) */
	_Atomic uint64_t acked, done, nak_rseq;
	_Atomic int nak;
	struct lb_rread rd[LB_RMA_RD];
	unsigned rd_head, rd_count;
	struct lb_rqp *live_next, *live_prev;   /* the live entries, for the scans (lock held) */
};

/* 256 entries, at a stable address from their first use until the link closes: the verbs layer reads its own queue
 * pair's entry without the lock (lb_rqp_find). Mapped on pages of their own and locked for the helper as they are
 * touched (lb_pin, on fault). */
struct lb_rqp_page {
	struct lb_rqp e[LB_RQP_PAGE];
	int pin;
};

struct lb_rresp {                       /* a response waiting to leave */
	uint32_t qpn;                   /* this end's queue pair, which answers */
	uint32_t rseq;
	uint8_t kind, code;
	uint32_t key, kgen;             /* a read: the key it reads, as it was when the read was taken */
	uint64_t raddr;
	uint32_t total, off;            /* and how much of it has left */
	uint64_t val;                   /* an atomic's answer (RDMANY_WIRE_RK_ARES): the value it found */
#ifdef RDMANY_TESTING
	uint64_t at_ns;                 /* when it was queued (RDMANY_TEST_RMA_DELAY_READS_MS) */
#endif
};

struct lb_ep {
	struct rdmany_link_ep ep;
	const struct rdmany_link_ops *lops;
	struct rdmany_link_end *link;
	atomic_flag lock;
	_Atomic uintptr_t owner;        /* the thread that holds the lock */
	unsigned window_log2;
	uint64_t window;
	uint8_t *fake;                  /* address range that stands for the BAR; never accessible */
	size_t fake_len;
	int verbose;
	uint64_t stall_ns;

	/* control page */
	uint32_t host_state, scratch, events, generation, refusal, rx_ctrl;
	uint64_t rx_addr;

	/* this end's receive area and the caller memory mapped beside it */
	uint8_t *area;
	size_t area_len;
	uint64_t area_bus;
	uint64_t *area_ok;              /* the area's pages (RDMANY_PAGE_SIZE) the peer may write, a bit each (lb_rx_allow) */
	size_t area_raw_lo;             /* raw stores land only from this offset of the area to its end (lb_rx_allow) */
	size_t area_hwm;                /* the end of the farthest write of the peer's into the area (lb_target): what a
	                                 * clear must reach (lb_clear_area) */
	uint64_t area_clears;           /* raised before each clear of the area (lb_clear_area; rx_clears) */
	struct lb_map maps[LB_MAX_MAPS];
	unsigned nmaps, map_hint;
	int area_zc;
	size_t area_zc_lo;              /* the receive area is registered with the link from this offset to its end */
	uint32_t open_free, open_top, open_hint, nopen;  /* the places of messages open: opens[], at the end */
	int ordered;                    /* RDMANY_LINK_ORDERED=1: a peer's one-sided writes land in address order where that
	                                 * is not the default (arm64: lb_rma_store) */
#ifdef RDMANY_TESTING
	int win_keep;                   /* RDMANY_TEST_WIN_KEEP_PEER=1 */
	int win_anywhere;               /* RDMANY_TEST_WIN_ANYWHERE=1 */
	int drop_answers;               /* RDMANY_TEST_RMA_DROP_ANSWERS=1 */
	uint64_t delay_reads_ns;        /* RDMANY_TEST_RMA_DELAY_READS_MS: read data leaves that long after its read came */
	uint64_t rseq_start;            /* RDMANY_TEST_RSEQ_START: the first request number a new entry expects */
	uint64_t cut_at, cut_seen;      /* RDMANY_TEST_RMA_CUT_AT: once that many bytes of one-sided writes have landed,
					 * the region of the write under way is removed, as a deregistration racing it
					 * would remove it (lb_test_cut); once */
	int greedy_skip;                /* rdmany_debug_r2_greedy: the rest of the round passes, up to a step back */
	uint32_t greedy_last;           /* the last frame seen meanwhile */
#endif

	/* zero copy */
	unsigned zc;
	size_t zc_min;
	uint32_t peer_features;
	struct lb_src srcs[LB_MAX_SRCS];
	unsigned nsrcs;
	int raw_tx;                     /* raw frames of a store are leaving: no other frame may go between them */
	uintptr_t armed_by;             /* the thread whose stores may leave straight from caller memory (mem_note) */
	uint64_t arm_mark;              /* the link's mark of the last frames it queued that way, 0: none */
	uint64_t raw_left;              /* receive: bytes of raw frames still to come */
	uint8_t *raw_dst;

	/* hello exchange */
	uint64_t session, peer_session;        /* peer_session: stored with release order, under the lock; read without it by
					 * lb_rma_session */
	int established;
	int lost_told;                  /* the loss of the peer's process now known was told (rdmany_link_lost_hook): once per
	                                 * death, whichever way it is found and however often (lb_peer_lost, lb_die); a new
	                                 * session established clears it */
	int dead;
	uint32_t peer_area_log2, peer_window, force_window;
	int hello_dirty;                /* a hello is owed: the registration changed, or the peer must learn it is known */
	uint64_t hello_due, hello_last; /* when the next periodic hello is due; when the last one was handed to the link */
	unsigned hello_fast;            /* hellos sent while not established on a link that cannot tell, since the open or
					 * the peer's last departure (lb_quiet): below hello_fast_max an unasked one goes at
					 * LB_HELLO_NS (lb_rx_n) */
	unsigned hello_fast_max;        /* LB_HELLO_FAST; the suite's RDMANY_TEST_TB_HELLO_FAST sets it */
	int quiet;                      /* the peer has departed (its goodbye, or taken for lost) and this end's position may
					 * not send first (RDMANY_LINK_CAP_NO_SEND_FIRST): nothing goes toward it until a hello is
					 * heard (lb_quiet, lb_rx) */

	/* transmit */
	uint32_t tx_fseq, peer_ack;
	uint8_t *burst;
	size_t burst_len, burst_cap;
	uint64_t burst_owners;          /* channels whose messages the burst carries (bit b: an index b modulo 64; lb_owner_bit) */
	uint32_t flush_raw;             /* the burst being flushed announces this many bytes of raw frames */

	/* keep-alive (links whose path can break while both ends live: RDMANY_LINK_CAP_KEEPALIVE) */
	uint64_t ka_period_ns, ka_timeout_ns;
	int ka_on;                      /* this end asks for keep-alive on this link */
	uint64_t ka_heard, ka_sent;     /* when the peer was last heard, when this end last sent; 0: not yet looked */
	uint64_t ka_left, ka_moved;     /* the link's count of frames that left this host (tx_state), and when this end's
					 * transmit side was last seen moving or empty; 0: not looked, or no reading */
	uint32_t ka_rx_seen, ka_tx_seen, ka_tick;

	/* receive */
	uint32_t rx_expect, ack_sent, ack_thresh;
	uint32_t rx_frames_left, rx_last_len;
	uint64_t op_left;
	uint32_t op_pad;
	uint8_t *op_dst;                /* where the two-sided operation being read lands: set at its header only, cleared at
					 * its end and at a one-sided operation's start (a guard: lb_frame) */
	int op_dst_set;                 /* op_dst was set by the operation under way (checked in the suite's builds) */
#ifdef RDMANY_TESTING
	int test_in_payload_done;       /* lb_test_closed_in_payload ran (closed-split) */
#endif
	unsigned op_kind;               /* the operation being read: RDMANY_WIRE_OP_WRITE (its data to op_dst), or RDMANY_WIRE_OP_DGRAM or
					 * RDMANY_WIRE_OP_GIDANN gathered in dg_buf because it straddles frames (lb_dgram_in) */
	uint32_t op_len;
	uint8_t rx_hops;                /* the routing header's relays passed, of the burst being read */

	/* datagrams (the engine's design notes, section 24) */
	int dgram_on;                   /* this end takes them (RDMANY_UD, 1 by default): its hello says so; when not,
					 * a datagram that comes all the same is dropped at the link and counted */
#ifdef RDMANY_TESTING
	int dgram_anyway;               /* RDMANY_TEST_UD_ANYWAY=1 (tests only): this end sends datagrams even toward a
					 * peer whose hello lacks RDMANY_WIRE_F_DGRAM, as a hostile peer would */
#endif
	int was_up;                     /* a peer was established on this link once: when it departs, RDMANY_DGS_LEFT */
	uint64_t st_dg_tx, st_dg_rx, st_dg_bad, st_gidann, st_dg_off;

	/* helper thread: applies and commits when the application does not call */
	pthread_t helper;
	int helper_on;
	_Atomic int helper_stop;
	_Atomic uint32_t calls;         /* progress calls of the application */
	unsigned helper_us;
	unsigned event_us;              /* the helper's period while a completion queue is armed (RDMANY_LINK_EVENT_US) */
	uint64_t event_hold_ns;         /* and for how long after it last saw one armed (RDMANY_LINK_EVENT_HOLD_MS) */
	/* a frame per period while the application polls and sends nothing: the link asks for it (a host interface
	 * that dozes without frames; link.h, keep_frame_us) */
	uint64_t kw_period_ns, kw_sent, kw_calls_at;
	uint32_t kw_tick, kw_tx_seen;
	uint64_t st_kw, st_kw_idle;
	/* bytes kept flowing toward the peer while the application polls and sends less itself (link.h,
	 * keep_warm_mbps): whole frames of nothing that the peer takes for acknowledgements */
	uint64_t warm_bps, warm_last, warm_seen;
	int64_t warm_credit;
	uint8_t *pad;
	uint64_t st_tx_bytes, st_warm;

	/* the helper's memory (RDMANY_LINK_HELPER_PIN; lb_pin) and its own delays */
	int pin_on;
	size_t ep_len, pad_len, stack_len;
	void *stack;                    /* the helper's stack, a guard page at its low end; NULL: the system's */
	int ep_pin, pad_pin, stack_pin, area_pin;       /* LB_PIN_* */
	uint64_t st_pin_asked, st_pin_locked;           /* bytes, over the endpoint's life */
	uint64_t hp_last, hp_max_gap, hp_late, hp_very_late;    /* the helper's alone; read at close once it ended */
	uint64_t hp_naps, hp_naps_short;        /* naps of the link's period, and short ones (a queue armed) */
	uint64_t hp_woken;                      /* naps of the link's period cut short by an arm (rdmany_link_arm) */
	uint64_t hp_short_ns, hp_short_since;   /* time in short naps, and since when (0: not now) */

	uint64_t st_silent;             /* peers taken for lost after the keep-alive's silence (lb_silence) */
	uint32_t st_pending_max;        /* the most frames of this end seen waiting in the link (tx_state) while it was not
					 * established, or at a keep-alive look */
	uint32_t st_close_pending;      /* frames of this end still waiting in the link when it closed toward no established
					 * peer (st_close_looked: the link told) */
	int st_close_looked;
	uint64_t st_bursts, st_tx_frames, st_rx_frames, st_ctl, st_waits, st_stray, st_helper;
	uint64_t st_stray_shut;         /* of st_stray: into caller memory mapped for receives, not open to the peer then */
	uint64_t st_stray_page;         /* of st_stray: into a page of the receive area not allowed to the peer (its table) */
	uint64_t st_prehello;           /* frames dropped before the hello exchange (rdmany_helper_stats pre_hello) */
	uint64_t st_open_scan, st_open_full;    /* places found only by a look at all of them; places refused (no room) */
	uint64_t st_open_stale;         /* places refused: asked for a binding of another peer session than now (lb_rx_open) */
	uint64_t st_raw_ops, st_raw_tx_direct, st_raw_tx_copy, st_raw_rx_ops, st_raw_rx_direct, st_raw_rx_copy;
	uint64_t st_stale_tx;           /* stores of sends or credits built for an earlier process of the peer's, dropped
					 * (lb_write) */

	/* one-sided operations (section "One-sided operations") */
	int rma_on;                     /* RDMANY_RMA (1 by default): announced (RDMANY_WIRE_F_RMA) and served */
	int atomic_on;                  /* with it, RDMANY_ATOMIC (1 by default): atomics announced (RDMANY_WIRE_F_ATOMIC) and served */
	struct lb_rkey **rk_tab;        /* the keys a peer may name, open addressing by key; NULL until the first */
	unsigned rk_cap, rk_n;
	uint32_t rk_gen;
	struct lb_rqp_page *_Atomic rq_pages[LB_RQP_PAGES];      /* by the number's bits 15:8; NULL until used */
	struct lb_rqp *rq_live;         /* the live entries (lock held) */
	unsigned rq_n;
	struct lb_rresp *resp;          /* the answers owed, a ring of resp_cap: LB_RMA_RESP_QP per live entry */
	unsigned resp_cap, resp_head, resp_n;
	int resp_pin;
	int rma_serving;                /* responses are being sent: a nested receive does not send them again */
	unsigned rma_sessions;          /* counts the peer sessions ended: answers being sent stop when it changes */
	int rma_left;                   /* the peer's header read closed (lb_rma_peer_closed): entries made until the next
					 * session is established take none (lb_rma_qp_set, lb_rma_session_start) */
	_Atomic unsigned rma_events;    /* counts refusals, refusals heard and sessions ended: a verbs layer looks
					 * at its queue pairs' state again when it changes */
	_Atomic unsigned rma_armed_qps; /* queue pairs that allow their peer a remote access, in RTR or RTS */
	int rma_used;                   /* the peer's session has sent a one-sided request: the progress thread may arm
					 * (a peer that never does, JACCL with its remote access flags, costs no thread) */
	int rma_pend;                   /* acknowledgements or a policy's word may be owed: lb_rma_serve has work */
	/* the one-sided operation being applied */
	uint8_t rop_buf[RDMANY_WIRE_ROP_LEN];    /* its header, gathered (it may lie across two frames) */
	unsigned rop_have;
	int op_rma;                     /* the data being taken belongs to a one-sided operation */
	struct rdmany_wire_rop cur;
	struct lb_rqp *cur_qp;
	struct lb_rkey *cur_key;
	uint8_t *wr_dst;                /* a write: where the next byte of its body goes; NULL: dropped */
	uint32_t wr_body;               /* bytes of the body still to come */
	uint8_t wr_tail[8];             /* the write's last bytes, stored after the rest (lb_rma_end) */
	uint8_t *wr_tail_dst;
	unsigned wr_tail_len, wr_tail_have;
	uint8_t *at_dst;                /* an atomic: its word, its operands gathered (they may lie across two frames) */
	uint8_t at_ops[RDMANY_WIRE_ATOMIC_OPS];
	unsigned at_have;
	struct lb_rread *sc_rd;         /* read data: the read it is for, and where in its buffers */
	int sc_i;
	size_t sc_off;
	/* the progress thread (lb_helper, "progress") */
	int prog_mode;                  /* LB_PROG_* */
	uint64_t prog_spin_ns;          /* the spin window after the last activity (LB_FOREVER: for as long as armed) */
	uint64_t prog_nap_ns;           /* then the length of one nap */
	uint64_t prog_naps_ns;          /* and how long the naps go on before the helper's period (LB_FOREVER: ever) */
	_Atomic uint64_t st_activity;   /* operation bursts applied: what restarts the spin window (never an
					 * acknowledgement, a keep-alive, a padding frame or a hello) */
	uint64_t pg_armed_ns, pg_spin_ns, pg_cpu_ns;    /* the helper's alone; read at close once it ended */
	uint64_t st_rma_req, st_rma_refused, st_rma_dropped, st_rma_resp, st_rma_served, st_rma_atomic;
	uint32_t test_src, test_src_from;       /* tests only (RDMANY_TEST_RMA_SRC): the source one queue pair's requests
						 * claim */
	int test_src_read;
	/* reliable link, stage R2 (lb_r2_*) */
	struct lb_r2 {
		int mine;                       /* this end announces RDMANY_WIRE_F_RESEND (RDMANY_LINK_CAP_R2, RDMANY_LINK_R2, no zero copy) */
		int forced;                     /* RDMANY_LINK_R2 set: 1 on, -1 off; 0 unset (by link) */
		const char *why_not;            /* why this end does not announce it (NULL: it does) */
		char die_why[256];              /* the reason given when a damaged frame ends the link (lb_rx_n) */
		int nocheck;                    /* this end asks that units go without their check (RDMANY_LINK_R2_NOCHECK) */
		int nocheck_said;               /* the line that says it holds toward this peer was printed */
		uint32_t retries;               /* RDMANY_LINK_R2_RETRIES */
		uint64_t rto0_ns, rto_ns;       /* the first time-out, and the present one */
		/* sender */
		uint8_t *store;                 /* frames sent in sequence and not acknowledged: frame f in slot f % frames */
		uint32_t *ulen;                 /* per slot: bytes of the unit that starts there; 0: a later frame of a unit */
		uint64_t *owners;               /* per slot: the channels whose messages the unit that starts there carries
						 * (lb_owner_bit; its tries count against them: over_own) */
		uint32_t frames;
		size_t store_len;
		int store_pin;
		uint32_t tail;                  /* fseq of the oldest unit kept; tx_fseq: none */
		uint32_t fails;                 /* tries the unit at tail has cost since the peer last acknowledged more */
		_Atomic uint32_t over[8];       /* over[r]: units whose count of tries went beyond r (link_over) */
		_Atomic uint32_t over_own[LB_R2_OWNERS][8];     /* over_own[b][r]: the same, of units that carried messages
								 * of a channel whose index is b modulo 64 */
		uint32_t nak_last;              /* the peer's last request served (its number) */
		int nak_known;
		int nak_since;                  /* a request of the peer's came since the timers last looked */
		uint64_t nak_in_ns;             /* the peer's last request came then (at a timer's look); 0: none yet */
		uint32_t resend_at;             /* a resend owed, from this frame */
		int resend_due;
		int resend_cont;                /* it is the rest of a round cut short (budget, AMD cap), not a new request */
		uint64_t round_go_ns;           /* the last round (at a request or a time-out) began then */
		uint32_t recover;               /* this end had sent up to this frame then: tries and the time-out start again
						 * only once the peer acknowledges up to it */
		int recovering;                 /* the peer has not yet */
		uint32_t pass_units;            /* units one pass of a round sends at most (the close's drain); 0: no cap but
						 * LB_R2_ROUND_FRAMES */
		uint64_t sent_ns;               /* the unit at tail was last sent (or the peer acknowledged more) then; 0: not
						 * looked at yet */
		uint64_t heard_ns;              /* the peer was last heard then (at a timer's look) */
		int heard;                      /* the peer was heard since the last look */
		int busy;                       /* units are being sent again: nothing new goes in sequence meanwhile */
		uint64_t round_ns;              /* the last round toward a link without flow control of its own ended then */
		int moved;                      /* the peer acknowledged more since then */
		uint8_t *park;                  /* the burst under construction, while units are sent again */
		size_t park_len;
		int parked;
		uint32_t tx_noseq;              /* frames sent outside the sequence */
		/* receiver */
		int discard;                    /* frames are let pass until the peer sends again from rx_expect */
		uint32_t skip;                  /* bytes of a unit let pass still to come */
		uint32_t want, got;             /* frames of the unit being gathered, frames of it here */
		uint32_t unit_len;
		int bad;                        /* one of them came damaged or of the wrong length */
		uint8_t *stage;                 /* the unit being gathered, its frames one after the other */
		uint32_t rx_noseq;              /* frames taken outside the sequence */
		uint32_t nak_serial;            /* this end's requests to send again, so far */
		uint64_t nak_ns;                /* when the last one left */
		int nak_owed;                   /* one could not leave yet */
		uint32_t nak_rounds;            /* requests repeated for the same frame while frames still arrived */
		uint32_t arrived;               /* frames that came (damaged ones too) since the last request */
		int ack_now;                    /* an acknowledgement is owed at once (after a resend, a unit taken twice) */
		uint64_t ack_since;             /* what was taken has waited for its acknowledgement since then; 0: nothing waits */
		uint32_t tick;
		uint64_t st_damaged, st_losses, st_naks_in, st_naks_out, st_rounds, st_resent, st_probes, st_dups;
		uint64_t st_badsum, st_resyncs, st_noseq;
		uint64_t st_cut, st_held;       /* rounds cut short (budget, AMD cap); requests held to one per time-out */
	} r2;
	/* the places of messages the peer may write now, in that caller memory (see "What a peer may write"); last, so
	 * that the fields every frame touches stay on the pages they were on */
	uint32_t open_chain[LB_OPEN_CHAINS];    /* slot plus one; 0: an empty chain */
	struct lb_open opens[LB_MAX_OPEN];
	/* a datagram or a GID announcement that straddles frames, gathered before it is handed on (on the endpoint's
	 * own pages, locked for the helper as the rest of the structure is; after the places, off the hot pages) */
	uint8_t dg_buf[RDMANY_WIRE_DGRAM_HDR + RDMANY_WIRE_DGRAM_MAX + 16];
	/* at exit, its lock was not had within the bound: left as it is (lb_lock_at_exit; the exiting thread's alone; at
	 * the very end, so that no field moves) */
	int exit_gaveup;
	/* the marginal link's line (backend.h, close_counts), at the very end so that no field moves: of
	 * r2.st_resent, the frames of probes (r2.st_probes), the oldest unit sent alone toward a silent peer (lb_r2_tick,
	 * on the time-out's path only), which the counts leave out; where lb_close writes its last counts, or NULL */
	uint64_t st_probe_frames;
	uint64_t st_recovered;                  /* losses made good on this link (lb_r2_trim), as lb_g_r2_recovered */
	struct rdmany_link_counts *close_counts;
};
_Static_assert(sizeof(struct rdmany_dgram) == RDMANY_WIRE_DGRAM_HDR, "a datagram's header is struct rdmany_dgram's layout");
_Static_assert(sizeof(struct rdmany_wire_gidann) + RDMANY_WIRE_GIDANN_MAX * 16 <= RDMANY_WIRE_DGRAM_HDR + RDMANY_WIRE_DGRAM_MAX, "an announcement fits");

/* The same, for the whole process (rdmany_debug_helper_stats): the helpers' delays, the links given up and the peers
 * taken for lost after a silence since the last reset, the bytes asked to be locked and locked for endpoints open
 * now. */
static _Atomic uint64_t lb_g_max_gap, lb_g_late, lb_g_very_late, lb_g_given_up, lb_g_given_up_ns;
static _Atomic uint64_t lb_g_peers_lost, lb_g_peers_lost_ns;
static _Atomic uint64_t lb_g_pending_max;
static _Atomic uint64_t lb_g_pin_asked, lb_g_pin_locked;
static _Atomic uint64_t lb_g_stray;
static _Atomic uint64_t lb_g_prehello;
static _Atomic uint64_t lb_g_prog_armed_ns, lb_g_prog_spin_ns, lb_g_prog_cpu_ns;      /* links closed so far */
static _Atomic uint64_t lb_g_pass_max;  /* the most bytes of read data one answer pass sent, any link */
static _Atomic uint64_t lb_g_naps, lb_g_naps_short, lb_g_woken;
#ifdef RDMANY_TESTING
/* The tests only (RDMANY_TESTING): the progress threads' naps of the helper's period, their naps over
 * (RDMANY_RMA_NAP_MS): what tells a thread that naps for ever from one that went back to its period, whatever the
 * period's phase (os-hold-naps-default's run that must fail). */
static _Atomic uint64_t lb_g_test_prog_period_naps;
uint64_t rdmany_debug_prog_period_naps(void);
uint64_t rdmany_debug_prog_period_naps(void)
{
	return atomic_load_explicit(&lb_g_test_prog_period_naps, memory_order_relaxed);
}
#endif

/* Completion events (glue.h). The count of armed queues, and the helpers in a nap of their link's period that an
 * arm may cut short (Linux: they wait on the count's word, lb_helper_doze). An arm that makes the count 1 while one
 * dozes wakes them all; otherwise it is an atomic add. The helper adds itself to lb_g_dozing before it waits and the
 * arm reads lb_g_dozing after its add, both sequentially consistent: either the arm sees the dozer and wakes it, or
 * the dozer's wait finds the count no longer 0 and does not sleep. */
unsigned int rdmany_link_armed;
static unsigned int lb_g_dozing;

#if defined(RDMANY_TESTING) && defined(__linux__)
/* RDMANY_TEST_NO_ARM_WAKE=1 (the suite's build only): an arm wakes no dozing helper, so that the suite sees the
 * scenario of the wake fail without it (events-arm-wakes-off-is-caught) */
static int lb_test_no_arm_wake(void)
{
	static int v = -1;
	int x = __atomic_load_n(&v, __ATOMIC_RELAXED);

	if (x < 0) {
		const char *e = getenv("RDMANY_TEST_NO_ARM_WAKE");

		x = e && *e && atoi(e) ? 1 : 0;
		__atomic_store_n(&v, x, __ATOMIC_RELAXED);
	}
	return x;
}
#endif

void rdmany_link_arm(void)
{
	if (__atomic_add_fetch(&rdmany_link_armed, 1, __ATOMIC_SEQ_CST) == 1 && __atomic_load_n(&lb_g_dozing, __ATOMIC_SEQ_CST)) {
#if defined(__linux__)
#ifdef RDMANY_TESTING
		if (lb_test_no_arm_wake())
			return;
#endif
		syscall(SYS_futex, &rdmany_link_armed, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
#endif
	}
}

void rdmany_link_disarm(void)
{
	__atomic_sub_fetch(&rdmany_link_armed, 1, __ATOMIC_RELAXED);
}
static _Atomic uint64_t lb_g_r2_damaged, lb_g_r2_losses, lb_g_r2_rounds, lb_g_r2_resent, lb_g_r2_dups, lb_g_r2_probes,
	lb_g_r2_recovered, lb_g_r2_acked;

/* Frames toward the peer are held back by the link itself: its window does not count. */
static inline int lb_hwfc(const struct lb_ep *t)
{
	return (t->peer_features & RDMANY_WIRE_F_HWFC) && (t->link->caps & RDMANY_LINK_CAP_HWFC);
}

/* [va, va + len) as whole pages, registered with the link for one direction: 1, or 0. */
static int lb_zreg(struct lb_ep *t, int rx, uint8_t *va, size_t len, int add)
{
	uintptr_t lo = (uintptr_t)va & ~(uintptr_t)(RDMANY_LINK_PAGE - 1);
	uintptr_t hi = ((uintptr_t)va + len + RDMANY_LINK_PAGE - 1) & ~(uintptr_t)(RDMANY_LINK_PAGE - 1);

	if (add)
		return t->lops->mem_reg && t->lops->mem_reg(t->link, rx, (void *)lo, hi - lo) == 0;
	if (t->lops->mem_unreg)
		t->lops->mem_unreg(t->link, rx, (void *)lo, hi - lo);
	return 0;
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- the helper thread's memory ------------------------------------------------------ */

#define LB_PIN_NONE     0                /* not asked (pinning off, or nothing there) */
#define LB_PIN_REFUSED  1                /* asked, the system refused */
#define LB_PIN_LOCKED   2

static size_t lb_page(void)
{
	long p = sysconf(_SC_PAGESIZE);
	return p > 0 ? (size_t)p : 4096;
}

static size_t lb_whole_pages(size_t len)
{
	size_t pg = lb_page();
	return (len + pg - 1) & ~(pg - 1);
}

/* Lock [p, p + len), whole pages that hold nothing else, for the helper thread; best effort, a refusal changes
 * nothing but the counts. onfault: each page when it is first touched, where the system can (Linux); elsewhere
 * the range is left alone. Returns a LB_PIN_* for lb_unpin. */
static int lb_pin(struct lb_ep *t, void *p, size_t len, int onfault)
{
	int rc;

	if (!t->pin_on || !p || !len)
		return LB_PIN_NONE;
#ifdef MLOCK_ONFAULT
	rc = onfault ? mlock2(p, len, MLOCK_ONFAULT) : mlock(p, len);
#else
	if (onfault)
		return LB_PIN_NONE;
	rc = mlock(p, len);
#endif
	t->st_pin_asked += len;
	atomic_fetch_add_explicit(&lb_g_pin_asked, len, memory_order_relaxed);
	if (rc)
		return LB_PIN_REFUSED;
	t->st_pin_locked += len;
	atomic_fetch_add_explicit(&lb_g_pin_locked, len, memory_order_relaxed);
	return LB_PIN_LOCKED;
}

/* Undo lb_pin, before the memory is freed. */
static void lb_unpin(void *p, size_t len, int pin)
{
	if (pin == LB_PIN_NONE)
		return;
	atomic_fetch_sub_explicit(&lb_g_pin_asked, len, memory_order_relaxed);
	if (pin != LB_PIN_LOCKED)
		return;
	munlock(p, len);
	atomic_fetch_sub_explicit(&lb_g_pin_locked, len, memory_order_relaxed);
}

/* Memory of this backend's own on pages that hold nothing else, zeroed, locked for the helper as asked: so that
 * unlocking it at close unlocks nothing another object (or the provider's mlockall) holds. NULL: none. */
static void *lb_pages(struct lb_ep *t, size_t len, int *pin)
{
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED)
		return NULL;
	*pin = lb_pin(t, p, len, 0);
	return p;
}

/* The same, locked page by page as they are touched (for large tables of which a part is used). */
static void *lb_pages_onfault(struct lb_ep *t, size_t len, int *pin)
{
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED)
		return NULL;
	*pin = lb_pin(t, p, len, 1);
	return p;
}

static size_t lb_page_round(size_t len)
{
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	return (len + pg - 1) / pg * pg;
}

/* One pass of the helper begins: the time since the one before is its delay. The helper's thread alone. */
static void lb_helper_mark(struct lb_ep *t)
{
	uint64_t now = now_ns(), gap = t->hp_last ? now - t->hp_last : 0, m;

	t->hp_last = now;
	if (!gap)
		return;
	if (gap > t->hp_max_gap)
		t->hp_max_gap = gap;
	m = atomic_load_explicit(&lb_g_max_gap, memory_order_relaxed);
	while (gap > m && !atomic_compare_exchange_weak_explicit(&lb_g_max_gap, &m, gap, memory_order_relaxed,
								  memory_order_relaxed))
		;
	if (gap > LB_LATE_NS) {
		t->hp_late++;
		atomic_fetch_add_explicit(&lb_g_late, 1, memory_order_relaxed);
	}
	if (gap > LB_VERY_LATE_NS) {
		t->hp_very_late++;
		atomic_fetch_add_explicit(&lb_g_very_late, 1, memory_order_relaxed);
	}
}

int rdmany_debug_helper_stats(struct rdmany_helper_stats *st, int reset)
{
#define LB_TAKE(v) (reset ? atomic_exchange_explicit(&(v), 0, memory_order_relaxed) : atomic_load_explicit(&(v), memory_order_relaxed))
	memset(st, 0, sizeof(*st));
	st->max_gap_us = LB_TAKE(lb_g_max_gap) / 1000;
	st->late_100ms = LB_TAKE(lb_g_late);
	st->late_1s = LB_TAKE(lb_g_very_late);
	st->given_up = LB_TAKE(lb_g_given_up);
	st->given_up_ns = LB_TAKE(lb_g_given_up_ns);
	st->peers_lost = LB_TAKE(lb_g_peers_lost);
	st->peers_lost_ns = LB_TAKE(lb_g_peers_lost_ns);
	st->tx_pending_max = LB_TAKE(lb_g_pending_max);
	st->stray = LB_TAKE(lb_g_stray);
	st->pre_hello = LB_TAKE(lb_g_prehello);
	st->naps = LB_TAKE(lb_g_naps);
	st->naps_short = LB_TAKE(lb_g_naps_short);
	st->naps_woken = LB_TAKE(lb_g_woken);
	st->r2_damaged = LB_TAKE(lb_g_r2_damaged);
	st->r2_losses = LB_TAKE(lb_g_r2_losses);
	st->r2_rounds = LB_TAKE(lb_g_r2_rounds);
	st->r2_resent = LB_TAKE(lb_g_r2_resent);
	st->r2_dups = LB_TAKE(lb_g_r2_dups);
	st->r2_probes = LB_TAKE(lb_g_r2_probes);
	st->r2_recovered = LB_TAKE(lb_g_r2_recovered);
	st->r2_acked_units = LB_TAKE(lb_g_r2_acked);
	st->pin_asked = atomic_load_explicit(&lb_g_pin_asked, memory_order_relaxed);
	st->pin_locked = atomic_load_explicit(&lb_g_pin_locked, memory_order_relaxed);
	st->rma_armed_us = LB_TAKE(lb_g_prog_armed_ns) / 1000;
	st->rma_spin_us = LB_TAKE(lb_g_prog_spin_ns) / 1000;
	st->rma_cpu_us = LB_TAKE(lb_g_prog_cpu_ns) / 1000;
	st->rma_pass_max = LB_TAKE(lb_g_pass_max);
#undef LB_TAKE
	return 0;
}

#define TBDBG(t, ...) do { if ((t)->verbose) { fprintf(stderr, "rdmany: tb %s port %u: ", (t)->link->spec, (t)->link->port); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* 0, or -1 when this very thread already holds the lock: a signal handler
 * that calls the library (an application that exits from one runs the
 * transport's detach) interrupted it. Waiting would never end; the caller
 * gives its operation up instead. Seen on the bench: a benchmark killed by
 * its alarm span forever in its exit handler. */
static int lb_lock(struct lb_ep *t)
{
	uintptr_t me = (uintptr_t)pthread_self();
	while (atomic_flag_test_and_set_explicit(&t->lock, memory_order_acquire)) {
		if (atomic_load_explicit(&t->owner, memory_order_relaxed) == me)
			return -1;
		rdmany_arch_pause();
	}
	atomic_store_explicit(&t->owner, me, memory_order_relaxed);
	return 0;
}

static int lb_trylock(struct lb_ep *t)
{
	if (atomic_flag_test_and_set_explicit(&t->lock, memory_order_acquire))
		return -1;
	atomic_store_explicit(&t->owner, (uintptr_t)pthread_self(), memory_order_relaxed);
	return 0;
}

static void lb_unlock(struct lb_ep *t)
{
	atomic_store_explicit(&t->owner, 0, memory_order_relaxed);
	atomic_flag_clear_explicit(&t->lock, memory_order_release);
}

/*
 * At exit (backend.h, rdmany_at_exit: the thread of the transport's walk), the lock is tried for LB_EXIT_LOCK_MS, never
 * waited for: another thread may hold it for as long as it waits for room at the peer (RDMANY_LINK_STALL_MS), be
 * stopped while it holds it, or be the thread a signal handler that called exit() interrupted, between the flag's
 * test and the owner's store, where lb_lock cannot tell that its own thread holds it. Not had: the link is left as it
 * is, as at an abnormal end (its peer hears nothing more, and loses this end at its keep-alive's limit), and not tried
 * again by this walk (exit_gaveup, the exiting thread's alone). Elsewhere: lb_lock. 0, or -1.
 */
#define LB_EXIT_LOCK_MS 100

#ifdef RDMANY_TESTING
/* RDMANY_TEST_EXIT_LOCK_UNBOUNDED=1 (the suite's build only): the lock at exit is waited for as before, for
 * exit-lock-held's run that must fail */
static int lb_test_exit_unbounded(void)
{
	const char *v = getenv("RDMANY_TEST_EXIT_LOCK_UNBOUNDED");

	return v && *v && atoi(v) != 0;
}
#endif

static int lb_lock_at_exit(struct lb_ep *t)
{
	struct timespec nap = { 0, 1000000 };

	if (!rdmany_at_exit)
		return lb_lock(t);
#ifdef RDMANY_TESTING
	if (lb_test_exit_unbounded())
		return lb_lock(t);
#endif
	if (t->exit_gaveup)
		return -1;
	for (int i = 0; i < LB_EXIT_LOCK_MS; i++) {
		if (!lb_trylock(t))
			return 0;
		nanosleep(&nap, NULL);
	}
	t->exit_gaveup = 1;
	return -1;
}

static void lb_rx(struct lb_ep *t);
static void lb_rma_session_end(struct lb_ep *t);

/* ---- the places of messages the peer may write (see "What a peer may write" at the top) ------------- */

/* The tests' switches that turn the receive-window checks off (RDMANY_TEST_WIN_*): compiled into the engine suite's own copy of
 * the library only (rdmany/engine/Makefile, RDMANY_TESTING), never into a library built to be used. */
#ifdef RDMANY_TESTING
#define LB_WIN_KEEP(t)          ((t)->win_keep)
#define LB_WIN_ANYWHERE(t)      ((t)->win_anywhere)
#define LB_DROP_ANSWERS(t)      ((t)->drop_answers)     /* a responder that answers nothing after a refusal (N1) */
#define LB_DELAY_READS_NS(t)    ((t)->delay_reads_ns)   /* read data held back (N6's tests) */
#define LB_RSEQ_START(t)        ((t)->rseq_start ? (uint32_t)(t)->rseq_start : 1u)
#define LB_UD_ANYWAY(t)         ((t)->dgram_anyway)
#else
#define LB_WIN_KEEP(t)          0
#define LB_WIN_ANYWHERE(t)      0
#define LB_DROP_ANSWERS(t)      0
#define LB_DELAY_READS_NS(t)    0
#define LB_RSEQ_START(t)        1u
#define LB_UD_ANYWAY(t)         0
#endif

/* The chain of a place's first byte. Places begin on 64 bytes (the transport's credit unit). */
static inline uint32_t lb_open_chain(uint64_t bus)
{
	_Static_assert(LB_OPEN_CHAINS == 1u << 11, "lb_open_chain gives 11 bits");
	return (uint32_t)(((bus >> 6) * 0x9E3779B97F4A7C15ull) >> 53);
}

static inline int lb_open_holds(const struct lb_open *o, uint64_t bus, uint64_t len)
{
	return o->len && bus >= o->bus && bus - o->bus < o->len && len <= o->len - (bus - o->bus);
}

/* Is [bus, bus + len) inside one place open now? The place hit last first (the rest of a message), then those that
 * begin there (a message's first store), then every place (a message's second store after another message's, or a
 * write where nothing is open: rare, and refused). Lock held. */
static int lb_open_find(struct lb_ep *t, uint64_t bus, uint64_t len)
{
	uint32_t i = t->open_hint;

	if (i && lb_open_holds(&t->opens[i - 1], bus, len))
		return 1;
	for (i = t->open_chain[lb_open_chain(bus)]; i; i = t->opens[i - 1].next)
		if (lb_open_holds(&t->opens[i - 1], bus, len))
			goto hit;
	for (i = 1; i <= t->open_top; i++)
		if (lb_open_holds(&t->opens[i - 1], bus, len)) {
			t->st_open_scan++;
			goto hit;
		}
	return 0;
hit:
	t->open_hint = i;
	return 1;
}

/* Slot i (plus one) closes, and goes back to the free list; a write under way into its place stops landing (what the
 * link already steered there lands: link.h, rx_place). Lock held. */
static void lb_open_drop(struct lb_ep *t, uint32_t i)
{
	struct lb_open *o = &t->opens[i - 1];
	uint32_t *p = &t->open_chain[lb_open_chain(o->bus)];

	while (*p && *p != i)
		p = &t->opens[*p - 1].next;
	if (*p)
		*p = o->next;
	if (t->op_dst >= o->va && t->op_dst < o->va + o->len)
		t->op_dst = NULL;
	if (t->raw_dst >= o->va && t->raw_dst < o->va + o->len) {
		t->raw_dst = NULL;
		if (t->lops->rx_place)
			t->lops->rx_place(t->link, NULL, 0);
	}
	o->len = 0;
	o->next = t->open_free;
	t->open_free = i;
	if (t->open_hint == i)
		t->open_hint = 0;
	t->nopen--;
}

/* Every place inside [bus, bus + len) closes; len 0: every place. Lock held. */
static void lb_open_drop_range(struct lb_ep *t, uint64_t bus, uint64_t len)
{
	for (uint32_t i = 1; i <= t->open_top && t->nopen; i++) {
		const struct lb_open *o = &t->opens[i - 1];
		if (o->len && (!len || (o->bus >= bus && o->bus - bus < len)))
			lb_open_drop(t, i);
	}
}

/* The peer is gone or new: nothing of the earlier exchange holds. The places of messages opened to its process close
 * with it: whoever is the peer next (at trust level 0 any user of the peer's host may claim the lane) writes into
 * none of them, and into no caller memory until this end offers it a place there (lb_rx_open). Every way a peer's
 * process stops being the peer comes here, under the lock, before any write of a new session can land
 * (lb_void_header). Lock held. */
static void lb_peer_reset(struct lb_ep *t)
{
	lb_rma_session_end(t);
	if (t->nopen && !LB_WIN_KEEP(t)) {
		TBDBG(t, "%u place(s) of messages opened to the peer's process are closed with it", t->nopen);
		lb_open_drop_range(t, 0, 0);
	}
	t->established = 0;
	/* What was built for the earlier process and not yet handed to the link never leaves: its stores name that
	 * process's memory (its credits, its slots, its arena), and the next commit would send them into the next
	 * process's once that one is established (rv-held-burst; a send does not commit, so its payload and record may
	 * wait here while a progress without commit takes the newcomer's hello). The sends it carried belong to the
	 * earlier process's channels, which die with it: a reliable one completes as retry exceeded or flushed when its
	 * channel is found dead (verbs_front.c, held_progress), an unreliable one completed at its post and its message is lost,
	 * as on a link that went. A burst set aside under stage R2 (lb_r2_park) is dropped too. */
	if (t->burst) {
		t->lops->tx_put(t->link, t->burst, 0);
		t->burst = NULL;
		t->burst_owners = 0;
	}
	t->r2.parked = 0;
	t->peer_area_log2 = 0;
	t->rx_frames_left = 0;
	t->op_left = 0;
	t->op_pad = 0;
	t->op_dst = NULL;
	t->op_dst_set = 0;
	t->rma_left = 0;                /* (read only with established, which only the next hello sets: tidiness) */
	t->op_kind = RDMANY_WIRE_OP_WRITE;
	t->raw_left = 0;
	t->raw_dst = NULL;
	t->peer_features = 0;
	t->ka_heard = t->ka_sent = 0;
	t->ka_moved = 0;
	if (t->lops->rx_place)
		t->lops->rx_place(t->link, NULL, 0);
	/* stage R2: nothing kept for that peer is asked for any more, nothing it sent is waited for */
	t->r2.tail = t->tx_fseq;
	t->r2.fails = 0;
	t->r2.rto_ns = t->r2.rto0_ns;
	t->r2.sent_ns = 0;
	t->r2.nak_known = 0;
	t->r2.resend_due = 0;
	t->r2.resend_cont = 0;
	t->r2.recovering = 0;
	t->r2.discard = 0;
	t->r2.skip = t->r2.want = t->r2.got = 0;
	t->r2.bad = 0;
	t->r2.nak_owed = 0;
	t->r2.nak_rounds = 0;
	t->r2.ack_now = 0;
	t->r2.ack_since = 0;
	t->events++;
}

/* The peer known so far is gone or replaced: void its header (the transport's, at the start of this end's receive
 * area), so that the transport's idle check (magic, session, state) ends the channels toward that peer at its next
 * poll, and never takes that header for the new peer's. On the card the new process's header is what tells the
 * survivor; on a cable the new process writes it only once its window is up, which may be long after its hello
 * (ISS-067), while this end's link knows at once. The session goes first: 0 is never a session a transport writes,
 * so a header that carries it reads as void even while the magic is still there.
 *
 * Nothing a new session wrote can be voided here. The caller holds the lock under which incoming writes are
 * applied (lb_rx), so the void falls between two frames. A process sends no write before its link is
 * established (lb_flush and lb_room drop bursts until then), and it is established only by a hello of this end
 * that echoes its session, which this end can send only once it has taken that process's hello. A sender's
 * frames arrive in order, so its hello is taken before any of its writes; and this end applies no write whose
 * burst does not carry the session it took from a hello (lb_frame). Hence: when the hello of a new session is
 * taken (lb_rx_hello), no write of that session has been applied; and where the peer's process is found gone,
 * either the process that took its place has at most had its hello taken (its writes wait for this end's answer
 * first), or its writes were applied and it is the very process the link reports gone. Lock held. */
static void lb_void_header(struct lb_ep *t)
{
	if (!t->area || t->area_len < RDMANY_SLOT_SIZE)
		return;                         /* nothing registered yet: nothing to void */
	if (__atomic_load_n((uint32_t *)(void *)(t->area + RDMANY_HDR_MAGIC), __ATOMIC_RELAXED) == RDMANY_HDR_MAGIC_VALUE)
		TBDBG(t, "the earlier peer's header in this end's memory is voided");
	__atomic_store_n((uint64_t *)(void *)(t->area + RDMANY_HDR_SESSION), 0, __ATOMIC_RELEASE);
	__atomic_store_n((uint32_t *)(void *)(t->area + RDMANY_HDR_MAGIC), 0, __ATOMIC_RELEASE);
}

/* A new process of the peer's: what the earlier one wrote into this end's receive area (its payloads in the bounce
 * arena, its slots and records in the table, its header page) is zeroed, page by page of those allowed to a peer,
 * up to the farthest it wrote (pages above were never touched: a clear does not back them). A process that takes the
 * lane next (at trust level 0 any user of the peer's host) never has an earlier process's payload handed to this
 * end's application by a record it stores without one (rv-peer-restart-arena). The count goes first and a fence
 * after it, so that a copy out of the area that overlapped the clear finds the count changed (transport.c,
 * chan_consume, rx_clears). Called where lb_void_header is at a new session: under the lock, before any write of
 * the new session can land. One memset of up to the bounce arena (8 MiB by default) per change of the peer's
 * process; nothing on the data path but the farthest-write mark. Lock held. */
static void lb_clear_area(struct lb_ep *t)
{
	if (!t->area || !t->area_ok || !t->area_hwm)
		return;
	__atomic_fetch_add(&t->area_clears, 1, __ATOMIC_SEQ_CST);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	size_t end = t->area_hwm < t->area_len ? t->area_hwm : t->area_len, cleared = 0;
	for (size_t p = 0; p * RDMANY_PAGE_SIZE < end; p++)
		if (t->area_ok[p / 64] >> (p % 64) & 1) {
			size_t at = p * RDMANY_PAGE_SIZE, n = t->area_len - at < RDMANY_PAGE_SIZE ? t->area_len - at : RDMANY_PAGE_SIZE;
			memset(t->area + at, 0, n);
			cleared += n;
		}
	TBDBG(t, "the earlier peer process's writes in this end's receive area cleared: %zu bytes", cleared);
	t->area_hwm = 0;
}

static const uint64_t *lb_rx_clears(struct rdmany_link_ep *ep)
{
	return &((struct lb_ep *)ep)->area_clears;
}

unsigned int rdmany_link_keepalive_direct_default;
unsigned int rdmany_link_keepalive_timeout_default_ms;
void (*rdmany_link_lost_hook)(const char *spec, const char *why);
void (*rdmany_link_pass_hook)(const char *spec);
void (*rdmany_dgram_rx_hook)(struct rdmany_link_ep *ep, const struct rdmany_dgram *h, const uint8_t *payload, uint32_t len);
void (*rdmany_gidann_rx_hook)(struct rdmany_link_ep *ep, unsigned int node, const uint8_t (*gids)[16], unsigned int count);
void (*rdmany_verbs_pass_hook)(void);
__thread struct rdmany_link_ep *rdmany_pass_link;        /* rdmany/backend.h */
void (*rdmany_link_thread_hook)(const char *role, unsigned period_us);     /* rdmany/link.h; NULL unless a link driver sets it */

/* The peer ended without a word (no goodbye): its process is gone, or another took its place. The link
 * itself stays; whoever asked to be told of a lost peer is. */
static void lb_peer_lost(struct lb_ep *t, const char *why)
{
	if (t->established && rdmany_link_lost_hook && !t->lost_told) {
		t->lost_told = 1;
		rdmany_link_lost_hook(t->link->spec, why);
	}
}

#ifdef RDMANY_TESTING
/* A switch of the suite's build (its variable set to a number other than 0), read at each call: they are rare paths */
static int lb_test_flag(const char *name)
{
	const char *v = getenv(name);

	return v && *v && atoi(v) != 0;
}
#endif

/* The peer has departed: its goodbye came, or it is taken for lost (its process gone, or silent for the keep-alive's
 * time-out). On a position that may not send first (link.h, RDMANY_LINK_CAP_NO_SEND_FIRST: an AMD host router's), this end
 * now sends nothing until it hears a hello (lb_rx_hello ends it): the module's rule R1 keeps such an end quiet on a
 * lane that has heard nothing, but a kept lane stays heard from the peer's previous process, and frames sent toward a
 * receive ring that is gone wait in the link. The lane is then released with them, and an AMD router's next adoption
 * of it cannot restart the transmit ring over frames pending: the new exchange stalls until the next credit sync
 * (5.1 s seen; the Linux device note, 31.17). On every position the link driver is told first (link.h,
 * peer_departed): what it sends of its own toward the peer stops too (a stripe's copies of the last hello on a lane
 * the peer had not heard yet kept going toward a peer killed before it answered, one every 20 ms to 1 s, and piled
 * up in the link: the flake of quiet-after-kill on two lanes). Every departure comes here. Lock held. */
static void lb_quiet(struct lb_ep *t, const char *why)
{
	if (t->lops->peer_departed)
		t->lops->peer_departed(t->link);
	/* where the link cannot tell, the peer's next process may come at once: the first hellos go fast again (lb_rx_n) */
#ifdef RDMANY_TESTING
	if (!lb_test_flag("RDMANY_TEST_TB_HELLO_NO_REARM"))
#endif
	t->hello_fast = 0;
	if (!(t->link->caps & RDMANY_LINK_CAP_NO_SEND_FIRST) || t->quiet)
		return;
	t->quiet = 1;
	TBDBG(t, "the peer has departed (%s), and this end's position may not send first: nothing goes toward it until a "
	      "hello is heard", why);
}

static void lb_die(struct lb_ep *t, const char *why)
{
	int first = !t->dead, up = t->established;

	if (first) {
		uint64_t none = 0;
		fprintf(stderr, "rdmany: tb %s port %u: the link is given up: %s\n", t->link->spec, t->link->port, why);
		atomic_fetch_add_explicit(&lb_g_given_up, 1, memory_order_relaxed);
		atomic_compare_exchange_strong(&lb_g_given_up_ns, &none, now_ns());
	}
	t->dead = 1;
	lb_peer_reset(t);
	/* The channels toward the peer end at their next look, as at a peer taken for lost (lb_silence), and not at the
	 * next look at the control page, a second or two later and only while the queue pairs are polled: the peer's
	 * header is voided. Not when the peer was closing in order (its header reads closed): the quiet rule's case,
	 * which a void would turn into a loss. The exception looks at the process's header only: a link given up after
	 * the peer's queue pairs' closes have landed but before its header reads closed ends those channels as a loss,
	 * not as an orderly close, which is right, since the link did fail. Nothing lands after this: the link is given
	 * up for good. */
	if (first && up && t->area && t->area_len >= RDMANY_SLOT_SIZE &&
	    __atomic_load_n((uint32_t *)(void *)(t->area + RDMANY_HDR_STATE), __ATOMIC_RELAXED) != RDMANY_STATE_CLOSED)
		lb_void_header(t);
	if (first && rdmany_link_lost_hook && !t->lost_told) {
		t->lost_told = 1;
		rdmany_link_lost_hook(t->link->spec, why);
	}
}

/* ---- reliable link, stage R2: what is kept for a resend ------------------------------ */

static inline int lb_r2_on(const struct lb_ep *t);

/* A line by default, written in one piece (one write on an unbuffered stderr), so that the lines of two processes
 * sharing an output do not cut into each other: stage R2's lines (lb_r2_settled, lb_r2_open). */
__attribute__((format(printf, 1, 2)))
static void lb_r2_line(const char *fmt, ...)
{
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	fputs(line, stderr);
}

/* Once the hellos have settled it, at each peer: whether frames are sent again on this link and why, in a line under
 * RDMANY_DEBUG; and by default, where this end asked for it (RDMANY_LINK_R2=1) and the peer did not announce it, a
 * line that says so. Lock held. */
static void lb_r2_settled(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;

	/* (TBDBG's own form, written in one piece: the line is read by the suite's runs, two processes to one output) */
	if (t->verbose)
		lb_r2_line("rdmany: tb %s port %u: frames %s sent again on this link (stage %s): %s%s\n", t->link->spec,
			   t->link->port, lb_r2_on(t) ? "are" : "are not", lb_r2_on(t) ? "R2" : "R1",
			   lb_r2_on(t) ? (r->forced > 0 ? "forced on here (RDMANY_LINK_R2=1)" : "on by default") :
			   r->why_not ? r->why_not : "the peer does not send frames again (it set RDMANY_LINK_R2=0, or its link "
			   "has it off by default)", lb_r2_on(t) ? ", and the peer has it too" : "");
	if (r->mine && r->forced > 0 && !(t->peer_features & RDMANY_WIRE_F_RESEND))
		lb_r2_line("rdmany: tb %s: RDMANY_LINK_R2=1 is set here, but the peer does not send frames again (it set "
			"RDMANY_LINK_R2=0, or its link has it off by default): nothing is sent again toward it, and a damaged "
			"frame ends the link\n", t->link->spec);
}

/* Why a damaged frame ends the link: this end does not send again, or its peer does not. */
static const char *lb_r1_damaged_why(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;

	if (r->mine)
		return "the link reported a damaged frame: the peer does not send frames again on this link (it set "
		       "RDMANY_LINK_R2=0, or its link has it off by default)";
	snprintf(r->die_why, sizeof(r->die_why), "the link reported a damaged frame: frames are not sent again on this "
		 "link (%s)", r->why_not ? r->why_not : "this end does not announce it");
	return r->die_why;
}

/* Stage R2 holds toward the peer: both ends announced it, and they know each other. */
static inline int lb_r2_on(const struct lb_ep *t)
{
	return t->r2.mine && t->established && (t->peer_features & RDMANY_WIRE_F_RESEND);
}

/* A round is under way: units being sent again, or the rest of a round owed (lb_r2_round). Nothing new leaves in
 * sequence before it: the peer, waiting for what is sent again, would let it pass and ask for it once more. */
static inline int lb_r2_behind(const struct lb_ep *t)
{
	return t->r2.busy || (t->r2.resend_due && t->r2.resend_cont);
}

/* Units carry their check and checks are verified, unless both ends asked to go without (RDMANY_LINK_R2_NOCHECK=1:
 * benchmarks only). The two ends reach the same answer: each reads the other's hello, which comes before its units. */
static inline int lb_r2_check(const struct lb_ep *t)
{
	return !(t->r2.nocheck && (t->peer_features & RDMANY_WIRE_F_NOCHECK));
}

/* The check a unit carries: rdmany_wire_sum, or 0 where the two ends go without. */
static inline uint32_t lb_r2_sum(const struct lb_ep *t, const struct rdmany_wire_bhdr *h, const uint8_t *body, size_t n)
{
	return lb_r2_check(t) ? rdmany_wire_sum(h, body, n) : 0;
}

/* A unit's check verified: 1 when it holds, or where the two ends go without. */
static inline int lb_r2_sum_ok(const struct lb_ep *t, const struct rdmany_wire_bhdr *h, const uint8_t *body, size_t n)
{
	return !lb_r2_check(t) || rdmany_wire_sum(h, body, n) == h->raw_len;
}

/* What this end sends in sequence is kept for a resend, unless the peer is known and takes no part (before it is
 * known, what it may ask for once it is is kept). */
static inline int lb_r2_keep(const struct lb_ep *t)
{
	return t->r2.store && (!t->established || (t->peer_features & RDMANY_WIRE_F_RESEND));
}

/* A unit's mask bit for the channel the calling thread stores for (rdmany_tx_owner, its queue pair's index), 0: none. */
static inline uint64_t lb_owner_bit(unsigned owner)
{
	return owner ? 1ull << (owner % LB_R2_OWNERS) : 0;
}

static inline uint32_t lb_frames_of(uint32_t len)
{
	return (len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
}

static inline uint8_t *lb_r2_slot(const struct lb_ep *t, uint32_t fseq)
{
	return t->r2.store + (size_t)(fseq % t->r2.frames) * RDMANY_LINK_FRAME;
}

/* The peer's acknowledgement has passed units at the tail: they are forgotten, and the oldest unit left starts with
 * no try against it and its time-out from the first. Lock held. */
#ifdef RDMANY_TESTING
/* Tests only (RDMANY_TEST_R2_TRIES_RESTART=1): the rule before the protection review's L17 back, the tries and the
 * time-out starting again at each unit the peer acknowledges: r2-one-unit-per-round-given-up must fail with it */
static int lb_test_tries_restart(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0) {
		const char *e = getenv("RDMANY_TEST_R2_TRIES_RESTART");
		atomic_store_explicit(&v, e && *e && atoi(e) ? 1 : 0, memory_order_relaxed);
	}
	return atomic_load_explicit(&v, memory_order_relaxed);
}

/* Tests only (RDMANY_TEST_SILENCE_KEEPS_PEER=1): a peer taken for lost is said lost and nothing more (lb_silence):
 * lost-peer-alive must fail with it */
static int lb_test_silence_keeps(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0) {
		const char *e = getenv("RDMANY_TEST_SILENCE_KEEPS_PEER");
		atomic_store_explicit(&v, e && *e && atoi(e) ? 1 : 0, memory_order_relaxed);
	}
	return atomic_load_explicit(&v, memory_order_relaxed);
}
#else
static inline int lb_test_tries_restart(void)
{
	return 0;
}

static inline int lb_test_silence_keeps(void)
{
	return 0;
}
#endif

static void lb_r2_trim(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;
	int moved = 0;

	if (!r->store)
		return;
	if (!lb_r2_keep(t)) {
		r->tail = t->tx_fseq;           /* nothing is kept toward a peer without stage R2 */
		return;
	}
	uint32_t units = 0;
	while (r->tail != t->tx_fseq) {
		uint32_t len = r->ulen[r->tail % r->frames], n = len ? lb_frames_of(len) : 1;
		if ((int32_t)(t->peer_ack - (r->tail + n)) < 0)
			break;
		if ((int32_t)(t->tx_fseq - (r->tail + n)) < 0) {
			r->tail = t->tx_fseq;   /* (never: a unit does not reach past what was sent) */
			moved = 1;
			units++;
			break;
		}
		r->tail += n;
		moved = 1;
		units++;
	}
#ifdef RDMANY_TESTING
	if (units)
		atomic_fetch_add_explicit(&lb_g_r2_acked, units, memory_order_relaxed);
#endif
	(void)units;
	if (moved) {
		r->sent_ns = 0;
		r->moved = 1;
		/* The tries and the time-out start again only once the peer has acknowledged all that this end had sent
		 * when the last round began: an advance that stops short of it is part of the same loss, and a peer that
		 * acknowledged one unit per round would otherwise keep both at their first values for ever (the
		 * protection review, L17).
		 * Each start needs progress: this block runs only when the oldest kept unit was acknowledged here (moved:
		 * the tail advanced by at least one whole unit, never on a request or a time-out alone), and once a round
		 * has begun (recovering) only when the acknowledgements reach all that had been sent when it began. So a
		 * peer cannot hold a link that makes no progress by acknowledging at chosen moments: every start of the
		 * tries is units of this end's taken by the peer, at least one, and in a loss at least all that was
		 * outstanding when its last round began; without progress the tries run out and the link is given up
		 * (r2-one-unit-per-round-given-up counts the starts, rdmany_helper_stats r2_recovered, and checks that they
		 * are at most the units acknowledged, r2_acked_units). */
		if (!r->recovering || (int32_t)(t->peer_ack - r->recover) >= 0 || lb_test_tries_restart()) {
			if (r->recovering && (int32_t)(t->peer_ack - r->recover) >= 0) {
				atomic_fetch_add_explicit(&lb_g_r2_recovered, 1, memory_order_relaxed);
				t->st_recovered++;      /* (only where a loss ends: nothing on a healthy link's path) */
			}
			r->recovering = 0;
			r->fails = 0;
			r->rto_ns = r->rto0_ns;
		}
	}
}

/* Room in the store for `frames` more frames in sequence, `reserve` of it kept for single frames: 1, or 0. Before
 * the peer is known, the oldest frames make way: nobody can ask for them yet. Lock held. */
static int lb_r2_room(struct lb_ep *t, uint32_t frames, uint32_t reserve)
{
	struct lb_r2 *r = &t->r2;

	if (!lb_r2_keep(t)) {
		r->tail = t->tx_fseq;
		return 1;
	}
	lb_r2_trim(t);
	while ((uint32_t)(t->tx_fseq - r->tail) + frames + reserve > r->frames) {
		if (t->established || r->tail == t->tx_fseq)
			return 0;
		uint32_t len = r->ulen[r->tail % r->frames], n = len ? lb_frames_of(len) : 1;
		r->tail = (int32_t)(t->tx_fseq - (r->tail + n)) < 0 ? t->tx_fseq : r->tail + n;
	}
	return 1;
}

/* A unit about to be handed to the link, copied into the store from tx_fseq on; lb_r2_commit makes it count once
 * the link took it. Lock held. */
static void lb_r2_put(struct lb_ep *t, const uint8_t *unit, uint32_t len)
{
	if (!lb_r2_keep(t))
		return;
	for (uint32_t k = 0, n = lb_frames_of(len); k < n; k++)
		memcpy(lb_r2_slot(t, t->tx_fseq + k), unit + (size_t)k * RDMANY_LINK_FRAME, k + 1 < n ? RDMANY_LINK_FRAME : len - k * RDMANY_LINK_FRAME);
}

static void lb_r2_commit(struct lb_ep *t, uint32_t len, uint64_t owners)
{
	struct lb_r2 *r = &t->r2;

	if (!lb_r2_keep(t))
		return;
	r->ulen[t->tx_fseq % r->frames] = len;
	r->owners[t->tx_fseq % r->frames] = owners;
	for (uint32_t k = 1, n = lb_frames_of(len); k < n; k++)
		r->ulen[(t->tx_fseq + k) % r->frames] = 0;
}

/* The peer's window as new frames may fill it. Toward a link that does not hold frames back itself, under stage R2,
 * half of it: frames sent again land on top of those still unread in the peer's ring, and the other half is their
 * room (with lb_r2_service's spacing of rounds). */
static uint32_t lb_window(const struct lb_ep *t)
{
	return lb_r2_on(t) && !lb_hwfc(t) ? t->peer_window / 2 : t->peer_window;
}

/* The largest burst this end builds: half of what the peer's window (and the store) holds beside the reserve. */
static size_t lb_burst_most(const struct lb_ep *t)
{
	size_t most = (size_t)(lb_window(t) - LB_RESERVE) / 2 * RDMANY_LINK_FRAME;

	if (lb_r2_keep(t) && (size_t)(t->r2.frames - LB_RESERVE) / 2 * RDMANY_LINK_FRAME < most)
		most = (size_t)(t->r2.frames - LB_RESERVE) / 2 * RDMANY_LINK_FRAME;
	return most;
}

/* Frames taken and sent so far, outside the sequence too: what the keep-alive and the keeper count (frames that
 * take no place in the sequence carry the same news). */
static inline uint32_t lb_rx_count(const struct lb_ep *t)
{
	return t->rx_expect + t->r2.rx_noseq;
}

static inline uint32_t lb_tx_count(const struct lb_ep *t)
{
	return t->tx_fseq + t->r2.tx_noseq;
}

/* ---- transmit ---------------------------------------------------------------------- */

/* One frame of kind HELLO, ACK or BYE. 0, or -EAGAIN when it cannot leave now. Under stage R2 an acknowledgement
 * takes no place in the sequence, and every frame but a hello carries its check. */
static int lb_send_ctl(struct lb_ep *t, unsigned kind)
{
	uint8_t buf[RDMANY_WIRE_HELLO_LEN];
	int r2 = lb_r2_on(t), noseq = r2 && kind == TBK_ACK;
	struct rdmany_wire_bhdr h = { .magic = RDMANY_WIRE_MAGIC, .kind = (uint16_t)kind, .fseq = t->tx_fseq, .ack = t->rx_expect,
			     .len = sizeof(h), .stag = (uint32_t)t->session };

	if (t->dead)
		return -EIO;
	if (t->quiet)
		return -EAGAIN;                 /* the peer has departed and this end may not send first (lb_quiet) */
	if (t->raw_tx)
		return -EAGAIN;                 /* raw frames are leaving: the peer takes whatever comes now for data */
	if (!noseq && lb_r2_behind(t))
		return -EAGAIN;                 /* units are being sent again: a new one in sequence goes after them */
	/* an established peer has a window; before that a hello goes out blind */
	if (t->established && !lb_hwfc(t) && (uint32_t)(t->tx_fseq - t->peer_ack) + 1 > t->peer_window)
		return -EAGAIN;
	/* room in the store; a goodbye leaves without, unkept (it is the last frame, nothing is sent again after) */
	int kept = !noseq && lb_r2_room(t, 1, 0);
	if (!noseq && !kept && kind != TBK_BYE)
		return -EAGAIN;
	if (kind == TBK_HELLO) {
		uint32_t features = RDMANY_WIRE_F_RAW | (t->zc && (t->link->caps & RDMANY_LINK_CAP_HWFC) ? RDMANY_WIRE_F_HWFC : 0) |
				    (t->ka_on ? RDMANY_WIRE_F_KEEPALIVE : 0) |
				    (t->link->caps & RDMANY_LINK_CAP_KEEPS_RX ? RDMANY_WIRE_F_KEEPS_RX : 0) | (t->rma_on ? RDMANY_WIRE_F_RMA : 0) |
				    (t->atomic_on ? RDMANY_WIRE_F_ATOMIC : 0) | (t->dgram_on ? RDMANY_WIRE_F_DGRAM : 0) |
				    (t->r2.mine ? RDMANY_WIRE_F_RESEND | (t->r2.nocheck ? RDMANY_WIRE_F_NOCHECK : 0) : 0);
		struct rdmany_wire_hello m = { t->session, t->peer_session, t->link->port,
				      (t->rx_ctrl & RDMANY_RX_COMMIT) ? (t->rx_ctrl & 0xFF) : 0, t->link->rx_window, features,
				      t->area_bus, 0 };
		h.len = RDMANY_WIRE_HELLO_LEN;
		memcpy(buf + sizeof(h), &m, sizeof(m));
	} else if (r2) {
		h.flags = TBW_F_SUM | (noseq ? TBW_F_NOSEQ : 0);
		h.raw_len = lb_r2_sum(t, &h, NULL, 0);
	}
	memcpy(buf, &h, sizeof(h));
	if (kept)
		lb_r2_put(t, buf, h.len);
	int rc = t->lops->tx_ctl(t->link, buf, h.len);
	if (rc == -EAGAIN)
		return rc;
	if (rc) {
		lb_die(t, "the link refused a frame");
		return -EIO;
	}
	if (noseq) {
		t->r2.tx_noseq++;
	} else {
		if (kept)
			lb_r2_commit(t, h.len, 0);         /* a hello or a goodbye: nobody's message */
		t->tx_fseq++;
	}
	t->ack_sent = t->rx_expect;
	t->st_ctl++;
	return 0;
}

struct lb_wait {
	uint64_t spins, start, next;
};

/* The caller cannot go on now: apply what arrived, then look whether the link
 * still lives. Returns -1 when the link is given up or the peer has gone. */
static int lb_wait(struct lb_ep *t, struct lb_wait *w)
{
	if (rdmany_at_exit)
		return -1;                      /* at exit nothing waits: what has no room is dropped (backend.h) */
	lb_rx(t);
	if (t->dead || !t->established)
		return -1;
	rdmany_arch_pause();
	if ((++w->spins & 0x3FF) != 0)
		return 0;
	uint64_t now = now_ns();
	if (!w->start) {
		w->start = now;
		w->next = now + 50000000ull;
		t->st_waits++;
		return 0;
	}
	if (now >= w->next) {
		w->next = now + 50000000ull;
		if (t->lops->peer_gone && t->lops->peer_gone(t->link)) {
			TBDBG(t, "the peer's process is gone");
			lb_peer_lost(t, "the peer's process is gone");
			lb_peer_reset(t);
			__atomic_store_n(&t->peer_session, 0, __ATOMIC_RELEASE);
			lb_void_header(t);
			lb_quiet(t, "its process is gone");
			return -1;
		}
	}
	if (t->stall_ns && now - w->start > t->stall_ns) {
		lb_die(t, "no room at the peer for too long (it does not consume: stopped, or not calling the library)");
		return -1;
	}
	return 0;
}

/* The burst under construction may leave now: no hello is owed (the peer must know this end before it gets
 * operations), the peer's window takes its frames, and under stage R2 no round is under way or owed (nothing new
 * leaves in sequence before it: lb_r2_behind) and the store has room for it. Lock held. */
static int lb_burst_may_go(struct lb_ep *t, uint32_t frames)
{
	return !t->hello_dirty && !lb_r2_behind(t) &&
	       (lb_hwfc(t) || (uint32_t)(t->tx_fseq - t->peer_ack) + frames + LB_RESERVE <= lb_window(t)) &&
	       lb_r2_room(t, frames, LB_RESERVE);
}

/* Hand the burst under construction to the link: tx_put's answer. 0: it is gone (under stage R2, kept in the store
 * and checked); -EAGAIN: the link has no room now; anything else is the link's refusal (the caller gives the link up).
 * Lock held, lb_burst_may_go checked. */
static int lb_burst_put(struct lb_ep *t)
{
	uint8_t *b = t->burst;
	size_t len = t->burst_len;
	uint32_t frames = (uint32_t)((len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME);
	/* a burst that ends in a raw operation says so in its header too: a link that carries several hosts' bursts
	 * (link_route.c) frames the raw data from it */
	struct rdmany_wire_bhdr h = { .magic = RDMANY_WIRE_MAGIC, .kind = TBK_OPS, .flags = t->flush_raw ? TBW_F_RAW : 0,
			     .fseq = t->tx_fseq, .ack = t->rx_expect, .len = (uint32_t)len,
			     .stag = (uint32_t)t->session, .raw_len = t->flush_raw };
	if (lb_r2_on(t)) {
		h.flags |= TBW_F_SUM;
		h.raw_len = lb_r2_sum(t, &h, b + sizeof(h), len - sizeof(h));
	}
	memcpy(b, &h, sizeof(h));
	lb_r2_put(t, b, (uint32_t)len);
	int rc = t->lops->tx_put(t->link, b, len);
	if (rc == 0) {
		lb_r2_commit(t, (uint32_t)len, t->burst_owners);
		t->tx_fseq += frames;
		t->ack_sent = t->rx_expect;
		t->burst = NULL;
		t->burst_owners = 0;
		t->st_bursts++;
		t->st_tx_frames += frames;
		t->st_tx_bytes += len;
	}
	return rc;
}

/* Send the burst under construction. 0, or -1: dropped (link down). Under stage R2 the burst may be set aside and
 * handed back in another space of the link while units are sent again during a wait (lb_r2_park): it is read from
 * t->burst at each turn. */
static int lb_flush(struct lb_ep *t)
{
	struct lb_wait w = { 0, 0, 0 };

	if (!t->burst)
		return 0;
	for (;;) {
		uint8_t *b = t->burst;
		size_t len = t->burst_len;
		uint32_t frames = (uint32_t)((len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME);
		if (!b)
			return -1;              /* set aside, and the link or the peer went before it came back */
		if (t->dead || !t->established) {
			t->lops->tx_put(t->link, b, 0);
			t->burst = NULL;
			return -1;
		}
		if (lb_burst_may_go(t, frames)) {
			int rc = lb_burst_put(t);
			if (rc == 0)
				return 0;
			if (rc != -EAGAIN && !rdmany_at_exit) {
				lb_die(t, "the link refused a burst");
				continue;
			}
		}
		if (lb_wait(t, &w) && rdmany_at_exit) {
			/* At exit nothing waits (lb_wait runs nothing there and answers -1): a burst that cannot leave now,
			 * or that the link refused (no lb_die: its hook may take locks), is dropped. Its frames never leave,
			 * so the peer takes this end for lost at its keep-alive's limit, as for any end that exits without
			 * its goodbye (the engine's design notes, section 30). */
			t->lops->tx_put(t->link, b, 0);
			t->burst = NULL;
			return -1;
		}
	}
}

/* The same without waiting, for a datagram's send (lb_dgram_send): 0, the burst left (or there was none, or only its
 * header); -EAGAIN, it stays for the next commit; -EPIPE, the link is down (the burst is dropped, as lb_flush drops
 * it). Lock held. */
static int lb_flush_try(struct lb_ep *t)
{
	if (!t->burst || t->burst_len <= sizeof(struct rdmany_wire_bhdr))
		return 0;
	if (t->dead || !t->established) {
		t->lops->tx_put(t->link, t->burst, 0);
		t->burst = NULL;
		return -EPIPE;
	}
	if (!lb_burst_may_go(t, (uint32_t)((t->burst_len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME)))
		return -EAGAIN;
	int rc = lb_burst_put(t);
	if (rc == 0 || rc == -EAGAIN)
		return rc;
	lb_die(t, "the link refused a burst");
	return -EPIPE;
}

/* A burst under construction with `need` bytes of room, without waiting: 0, -EAGAIN or -EPIPE. Lock held. */
static int lb_room_try(struct lb_ep *t, size_t need)
{
	if (t->burst && t->burst_cap - t->burst_len >= need)
		return 0;
	if (t->burst) {
		int rc = lb_flush_try(t);
		if (rc)
			return rc;
		if (t->burst)                   /* only its header, and too small: never with a datagram's sizes */
			return -EAGAIN;
	}
	size_t cap = 0;
	uint8_t *b = t->lops->tx_get(t->link, &cap);
	if (!b)
		return -EAGAIN;
	size_t most = lb_burst_most(t);   /* (the peer's window, and stage R2's store) */
	t->burst = b;
	t->burst_cap = cap < most ? cap : most;
	t->burst_len = sizeof(struct rdmany_wire_bhdr);
	t->burst_owners = 0;
	return t->burst_cap - t->burst_len >= need ? 0 : -EAGAIN;
}

/* A burst under construction with `need` bytes of room. 0, or -1: link down. */
static int lb_room(struct lb_ep *t, size_t need)
{
	struct lb_wait w = { 0, 0, 0 };

	for (;;) {
		if (t->dead || !t->established) {
			if (t->burst) {
				t->lops->tx_put(t->link, t->burst, 0);
				t->burst = NULL;
			}
			return -1;
		}
		if (t->burst && t->burst_cap - t->burst_len >= need)
			return 0;
		if (t->burst) {
			if (lb_flush(t))
				return -1;
			continue;
		}
		size_t cap = 0;
		uint8_t *b = t->lops->tx_get(t->link, &cap);
		if (b) {
			/* never more than the peer's window (or the store) can take at once */
			size_t most = lb_burst_most(t);
			t->burst = b;
			t->burst_cap = cap < most ? cap : most;
			t->burst_len = sizeof(struct rdmany_wire_bhdr);
			t->burst_owners = 0;
			continue;
		}
		if (lb_wait(t, &w) && rdmany_at_exit)
			return -1;              /* at exit nothing waits: the store is left out */
	}
}

/* The source region that holds [src, src + n), registered with the link at its first use: 1, or 0. */
static int lb_src_ready(struct lb_ep *t, const uint8_t *src, size_t n)
{
	for (unsigned i = 0; i < t->nsrcs; i++) {
		struct lb_src *r = &t->srcs[i];
		if (src < r->va || (size_t)(src - r->va) > r->len || n > r->len - (size_t)(src - r->va))
			continue;
		if (!r->zc) {
			r->zc = lb_zreg(t, 0, r->va, r->len, 1) ? 1 : -1;
			TBDBG(t, "source region %p+%zu: %s", (void *)r->va, r->len,
			      r->zc > 0 ? "registered with the link, large stores leave straight from it" : "not registered, copied");
		}
		return r->zc > 0;
	}
	return 0;
}

/* One store as a raw operation: its header ends a burst, its data follows as
 * raw frames, straight from the caller's memory when the link can. 0: done
 * (or dropped: link down), -1: not sent this way, nothing was sent. Lock held. */
static int lb_write_raw(struct lb_ep *t, uint64_t off, const uint8_t *src, size_t n)
{
	int direct = (t->zc & LB_ZC_TX) && (t->link->caps & RDMANY_LINK_CAP_RAW) && t->lops->tx_raw && t->lops->tx_done &&
		     t->armed_by == (uintptr_t)pthread_self() && lb_src_ready(t, src, n);
	struct lb_wait w = { 0, 0, 0 };
	uint64_t mark = 0;
	int pinned = 0;

	if (!direct && !(t->zc & LB_ZC_RAW))
		return -1;
	if (n > 0xFFFFFFFFu)
		return -1;
	if (lb_room(t, 2 * sizeof(struct rdmany_wire_op)))
		return 0;
	struct rdmany_wire_op op = { RDMANY_WIRE_OP_RAW, (uint32_t)n, off };
	memcpy(t->burst + t->burst_len, &op, sizeof(op));
	t->burst_len += sizeof(op);
	t->flush_raw = (uint32_t)n;
	int flushed = lb_flush(t);
	t->flush_raw = 0;
	if (flushed)
		return 0;
	t->raw_tx = 1;
	t->st_raw_ops++;
	while (n && !t->dead && t->established) {
		uint64_t want = (n + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
		if (!lb_hwfc(t)) {
			/* a peer whose link reuses its receive slots: stay inside its window */
			uint32_t used = (uint32_t)(t->tx_fseq - t->peer_ack) + LB_RESERVE;
			if (used >= t->peer_window) {
				if (lb_wait(t, &w) && rdmany_at_exit)
					break;  /* at exit nothing waits: the rest is left out */
				continue;
			}
			if (want > t->peer_window - used)
				want = t->peer_window - used;
		}
		size_t take = want * RDMANY_LINK_FRAME < n ? (size_t)(want * RDMANY_LINK_FRAME) : n;
		if (direct) {
			ssize_t q = t->lops->tx_raw(t->link, src, take, &mark);
			if (q == 0) {
				if (lb_wait(t, &w) && rdmany_at_exit)
					break;
				continue;
			}
			if (q == -ENOENT) {
				direct = 0;             /* the registration went away: the rest is copied */
				continue;
			}
			if (q < 0) {
				lb_die(t, "the link refused raw frames");
				break;
			}
			take = (size_t)q;
			pinned = 1;
			t->st_raw_tx_direct += take;
		} else {
			size_t cap = 0;
			uint8_t *b = t->lops->tx_get(t->link, &cap);
			int rc;
			if (!b) {
				if (lb_wait(t, &w) && rdmany_at_exit)
					break;
				continue;
			}
			if (take > cap)
				take = cap;             /* whole frames: cap is a multiple of the frame size */
			memcpy(b, src, take);
			while ((rc = t->lops->tx_put(t->link, b, take)) == -EAGAIN)
				if (lb_wait(t, &w))
					break;
			if (rc) {
				if (rc == -EAGAIN)
					t->lops->tx_put(t->link, b, 0);
				else
					lb_die(t, "the link refused raw frames");
				break;
			}
			t->st_raw_tx_copy += take;
		}
		uint32_t frames = (uint32_t)((take + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME);
		t->tx_fseq += frames;
		t->st_tx_frames += frames;
		t->st_tx_bytes += take;
		src += take;
		n -= take;
		w.spins = 0;
		w.start = 0;
	}
	/* frames that point into the caller's memory are queued, not gone: the caller learns when through tx_done */
	if (pinned)
		t->arm_mark = mark;
	t->raw_tx = 0;
	return 0;
}

/* Queue one write operation, cut over bursts as needed. Lock held. */
static void lb_write(struct lb_ep *t, uint64_t off, const uint8_t *src, size_t n)
{
	/* a store of a send or a credit built for an earlier process of the peer's (rdmany_tx_session): dropped, even if a new
	 * session was established while the send was under way (its hello and its echo taken during the send's own waits
	 * or by the helper): the rest of that send never lands in the next process's memory, nor a credit of the earlier
	 * binding's receive (the transport checks the session before it places a receive, chan_session_now; this catches
	 * a hello taken between that check and the store) */
	if (rdmany_tx_session && rdmany_tx_session != t->peer_session) {
		t->st_stale_tx++;
		return;
	}
	/* (no raw operation under stage R2: an end with zero copy on does not announce it) */
	if (n >= t->zc_min && (t->zc & (LB_ZC_TX | LB_ZC_RAW)) && !lb_r2_on(t)) {
		if (!(t->link->caps & RDMANY_LINK_CAP_RAW_PIECES)) {
			if (lb_write_raw(t, off, src, n) == 0)
				return;
		} else {
			/* A raw operation carries no acknowledgement and lets none leave while its
			 * frames go. Where the window is small against the message and both ends may
			 * send at once, each would wait for an acknowledgement the other cannot send.
			 * In pieces of half the peer's window, each announced by a burst (whose header
			 * acknowledges), and each started only when all of it fits the window, no end
			 * ever waits inside a piece. */
			size_t most = (size_t)(t->peer_window > 4 * LB_RESERVE ? (t->peer_window - LB_RESERVE) / 2 : LB_RESERVE) * RDMANY_LINK_FRAME;
			while (n >= t->zc_min) {
				size_t piece = n < most ? n : most;
				/* the whole piece must fit the window before it starts: while this end waits
				 * here it still acknowledges, in the middle of a piece it could not */
				struct lb_wait w = { 0, 0, 0 };
				uint32_t frames = (uint32_t)((piece + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME) + 1;
				if (t->burst && t->burst_len > sizeof(struct rdmany_wire_bhdr) && lb_flush(t))
					return;
				while (!lb_hwfc(t) && (uint32_t)(t->tx_fseq - t->peer_ack) + frames + LB_RESERVE > t->peer_window)
					if (lb_wait(t, &w))
						return;
				if (lb_write_raw(t, off, src, piece))
					break;          /* not this way: the rest goes in bursts */
				off += piece;
				src += piece;
				n -= piece;
			}
			if (!n)
				return;
		}
	}
	/* a link of several lanes sizes its bursts from the store, so that it leaves on all of them at once */
	if (n > RDMANY_LINK_FRAME && t->lops->tx_plan)
		t->lops->tx_plan(t->link, n);
	while (n) {
		if (lb_room(t, 2 * sizeof(struct rdmany_wire_op)))
			return;
		size_t room = (t->burst_cap - t->burst_len - sizeof(struct rdmany_wire_op)) & ~(size_t)15;
		size_t chunk = n < room ? n : room;
		size_t padded = (chunk + 15) & ~(size_t)15;
		struct rdmany_wire_op op = { RDMANY_WIRE_OP_WRITE, (uint32_t)chunk, off };
		uint8_t *p = t->burst + t->burst_len;
		t->burst_owners |= lb_owner_bit(rdmany_tx_owner);
		memcpy(p, &op, sizeof(op));
		memcpy(p + sizeof(op), src, chunk);
		if (padded != chunk)
			memset(p + sizeof(op) + chunk, 0, padded - chunk);
		t->burst_len += sizeof(op) + padded;
		off += chunk;
		src += chunk;
		n -= chunk;
		if (t->burst_cap - t->burst_len < 2 * sizeof(struct rdmany_wire_op))
			lb_flush(t);
	}
}

/* ---- receive ----------------------------------------------------------------------- */

#define LB_SHUT (-2)                    /* lb_target's *which: caller memory mapped for receives, not open to the peer */
#define LB_PAGE_SHUT (-3)               /* the same: a page of the receive area not allowed to the peer (lb_rx_allow) */

/* Every page of the area that [off, off + len) touches is allowed to the peer (lb_rx_allow). Lock held. */
static int lb_area_ok(const struct lb_ep *t, uint64_t off, uint64_t len)
{
	if (!t->area_ok)
		return 0;
	for (uint64_t p = off / RDMANY_PAGE_SIZE; p <= (off + len - 1) / RDMANY_PAGE_SIZE; p++)
		if (!(t->area_ok[p / 64] >> (p % 64) & 1))
			return 0;
	return 1;
}

/* Where a write to window offset off lands on this host, or NULL. *which: -1
 * the receive area, else the index of the caller memory it lands in; with NULL,
 * LB_SHUT when it falls in caller memory the peer may not write now, LB_PAGE_SHUT
 * when it touches a page of the area not allowed to the peer (see "What a peer
 * may write" at the top), else -1. */
static uint8_t *lb_target(struct lb_ep *t, uint64_t off, uint64_t len, int *which)
{
	*which = -1;
	if (!t->area || !(t->rx_ctrl & RDMANY_RX_COMMIT) || len > t->window || off > t->window - len)
		return NULL;
	if (off < t->area_len && len <= t->area_len - off) {
		if (len && !LB_WIN_ANYWHERE(t) && !lb_area_ok(t, off, len)) {
			*which = LB_PAGE_SHUT;
			return NULL;
		}
		if (off + len > t->area_hwm)
			t->area_hwm = off + len;
		return t->area + off;
	}
	uint64_t bus = t->area_bus + off;
	for (unsigned k = 0; k < t->nmaps; k++) {
		unsigned i = (t->map_hint + k) % t->nmaps;
		const struct lb_map *m = &t->maps[i];
		if (bus >= m->bus && bus - m->bus < m->len && len <= m->len - (bus - m->bus)) {
			if (!LB_WIN_ANYWHERE(t) && !lb_open_find(t, bus, len)) {
				*which = LB_SHUT;
				return NULL;
			}
			t->map_hint = i;
			*which = (int)i;
			return m->va + (bus - m->bus);
		}
	}
	return NULL;
}

/* A frame of the peer's dropped before the hello exchange (lb_rx): what it still held for an earlier process of this
 * end, landing in a fresh lane, typically. Counted (the closing line, rdmany_helper_stats pre_hello); nothing else. */
static void lb_prehello(struct lb_ep *t)
{
	t->st_prehello++;
	atomic_fetch_add_explicit(&lb_g_prehello, 1, memory_order_relaxed);
}

/* A write of the peer's outside what this host registered, before its receive area was committed, or into caller
 * memory mapped for receives where none is open to that peer (which, from lb_target): dropped and counted (the close
 * line's "writes outside the registered memory"; rdmany_debug_helper_stats). The first one of each kind is said under
 * RDMANY_DEBUG with its place, so that a count at close can be told apart: one before the commit at set-up, or one
 * into memory this host has already let go at its end, from one in the middle of the exchange, and those from a
 * write into caller memory that the peer was not offered (a peer that writes where it has no credit, or a later
 * process of the peer's into memory offered to an earlier one). */
static void lb_stray(struct lb_ep *t, uint64_t off, uint64_t len, const char *what, int which)
{
	t->st_stray++;
	atomic_fetch_add_explicit(&lb_g_stray, 1, memory_order_relaxed);
	if (which == LB_SHUT) {
		if (!t->st_stray_shut++)
			TBDBG(t, "a %s of the peer's into caller memory mapped for receives where none is open to it, dropped: "
			      "window offset 0x%llx, %llu bytes; %u registrations, %u places of messages open; %llu frames "
			      "received before it", what, (unsigned long long)off, (unsigned long long)len, t->nmaps, t->nopen,
			      (unsigned long long)t->st_rx_frames);
		return;
	}
	if (which == LB_PAGE_SHUT) {
		if (!t->st_stray_page++)
			TBDBG(t, "a %s of the peer's into a part of the receive area not allowed to it (a page of the table this "
			      "end has not backed for a binding, or a raw store outside the bounce arena), dropped: window offset "
			      "0x%llx, %llu bytes; %llu frames received before it", what, (unsigned long long)off,
			      (unsigned long long)len, (unsigned long long)t->st_rx_frames);
		return;
	}
	if (t->st_stray - t->st_stray_shut - t->st_stray_page == 1)
		TBDBG(t, "a %s of the peer's outside the registered memory, dropped: window offset 0x%llx, %llu bytes; receive "
		      "area %s, %llu bytes, %u other registrations; %llu frames received before it", what,
		      (unsigned long long)off, (unsigned long long)len,
		      !t->area ? "absent" : (t->rx_ctrl & RDMANY_RX_COMMIT) ? "committed" : "not yet committed",
		      (unsigned long long)t->area_len, t->nmaps, (unsigned long long)t->st_rx_frames);
}

/* A raw operation was read: len bytes for window offset off follow as raw
 * frames. Tell the link where its whole frames belong, if it can receive
 * straight into that memory. */
static void lb_raw_begin(struct lb_ep *t, uint64_t off, uint32_t len)
{
	int which = -1;

	t->raw_left = len;
	t->raw_dst = lb_target(t, off, len, &which);
	t->st_raw_rx_ops++;
	if (t->raw_dst && which < 0 && off < t->area_raw_lo && !LB_WIN_ANYWHERE(t)) {
		/* a raw store outside the bounce arena: no honest peer sends one (the header page and the table take
		 * single stores), and registering from there would wire the table (up to 128 MiB) with the link */
		t->raw_dst = NULL;
		which = LB_PAGE_SHUT;
	}
	if (!t->raw_dst) {
		lb_stray(t, off, len, "raw", which);
		return;
	}
	if (!(t->zc & LB_ZC_RX) || !(t->link->caps & RDMANY_LINK_CAP_PLACE) || !t->lops->rx_place || len < 2 * RDMANY_LINK_FRAME)
		return;
	int *zc = which < 0 ? &t->area_zc : &t->maps[which].zc;
	if (which < 0) {
		/* The receive area holds the peer's header page and its table of slots (up to 128 MiB, written only by
		 * operations) before the bounce arena that raw stores land in: only the arena's part is registered,
		 * from the lowest page a raw store has reached to the end, grown downward when one reaches lower. */
		size_t lo = (size_t)(t->raw_dst - t->area) & ~(size_t)(RDMANY_LINK_PAGE - 1);
		if (lo < (t->area_raw_lo & ~(size_t)(RDMANY_LINK_PAGE - 1)) && !LB_WIN_ANYWHERE(t))
			lo = t->area_raw_lo & ~(size_t)(RDMANY_LINK_PAGE - 1);     /* never below the arena (lb_rx_allow) */
		if (*zc > 0 && lo < t->area_zc_lo) {
			lb_zreg(t, 1, t->area + t->area_zc_lo, t->area_len - t->area_zc_lo, 0);
			*zc = 0;
		}
		if (!*zc)
			t->area_zc_lo = lo;
	}
	if (!*zc) {
		uint8_t *va = which < 0 ? t->area + t->area_zc_lo : t->maps[which].va;
		size_t mlen = which < 0 ? t->area_len - t->area_zc_lo : t->maps[which].len;
		*zc = lb_zreg(t, 1, va, mlen, 1) ? 1 : -1;
		TBDBG(t, "receive memory %p+%zu: %s", (void *)va, mlen,
		      *zc > 0 ? "registered with the link, raw frames land straight in it" : "not registered, raw frames are copied");
	}
	if (*zc > 0)
		t->lops->rx_place(t->link, t->raw_dst, len / RDMANY_LINK_FRAME);
}

/* An entry of a record or credit ring is one 64-bit store on the card: keep it one here. */
static inline void lb_apply(uint8_t *dst, const uint8_t *src, size_t n)
{
	if (n == 8 && !((uintptr_t)dst & 7)) {
		uint64_t v;
		memcpy(&v, src, 8);
		__atomic_store_n((uint64_t *)(void *)dst, v, __ATOMIC_RELEASE);
	} else if (n == 4 && !((uintptr_t)dst & 3)) {
		uint32_t v;
		memcpy(&v, src, 4);
		__atomic_store_n((uint32_t *)(void *)dst, v, __ATOMIC_RELEASE);
	} else {
		memcpy(dst, src, n);
	}
}

/* ---- one-sided operations ------------------------------------------------------------------------ */

/*
 * RDMA write, the write of a write with immediate, and read (the engine's design notes, section 22), between two ends whose
 * hellos both carry RDMANY_WIRE_F_RMA; fetch-and-add and compare-and-swap between two whose hellos carry RDMANY_WIRE_F_ATOMIC too. The
 * immediates themselves travel in the transport's records (transport.h, RDMANY_REC_IMM): a send with immediate needs
 * nothing of this back end.
 *
 * What the verbs layer keeps here (struct rdmany_rma_ops): the keys a peer may name (regions registered with a remote
 * access flag) and its queue pairs as their peers' requests see them. A request names a queue pair of this link and a
 * key; the applier checks every segment of it against these tables, in one function (lb_rma_req_begin), and nothing
 * the requester says is trusted:
 *   a. the queue pair exists, serves the peer session now established (a new process at the far end never inherits
 *      an earlier one's access: lb_rma_session_end), has refused nothing yet, is ready to receive or to send, and its
 *      peer is the request's sender;
 *   b. the request's shape, before anything about the key, so that no answer tells a guesser that a key was valid:
 *      the kind on this queue pair's type, the request number in order, segments that follow one another and add up,
 *      reads and atomics within the queue pair's max_dest_rd_atomic, an atomic's address a multiple of 8;
 *   c. the queue pair allows that access;
 *   d. a request of no length is applied with nothing more looked at and no address computed;
 *   e, f. the key names a region of this end, with the access, in the queue pair's protection domain;
 *   g. the segment (a read: the whole read; an atomic: its 8 bytes) lies inside the region, overflow-safe; h. the
 *      translation, and an atomic's word 8-byte aligned in this host's memory.
 * A refusal answers a reliable queue pair's peer with a NAK that says only "remote access error" or "invalid
 * request" (never which check failed), and the queue pair applies nothing more from then on, before anything further
 * of its peer is parsed: one guess of a key per queue pair. The reason goes to this end's own line, and a glue's
 * policy is told (rdmany_qp_failed_hook). An unreliable queue pair drops the request, as InfiniBand's do, and goes on,
 * up to its LB_RMA_UC_REFUSALS-th refusal, which fails it as a reliable queue pair's first does (no NAK: an unreliable
 * queue pair answers nothing): a peer guesses keys at most that many times per unreliable queue pair, never without
 * end and silently at the applier's rate.
 *
 * Every store goes through one function that checks its destination against its region again (lb_rma_store), so
 * that a fault in the checks above stops the link instead of writing elsewhere. Data is copied by this end's CPU:
 * no one-sided write is placed by the controller in this version, so that once a region's removal returns (key_del,
 * under this back end's lock, which the applier holds) nothing lands in it any more.
 *
 * Landing order. A queue pair's requests are applied in the order sent. The last bytes of a write, at most 8 and
 * never before its first byte, are stored after the rest of it, behind a store fence, and a fence follows them: a
 * reader polling the last byte, or a flag written by a write of its own, never sees it before the data that came
 * before on the queue pair. A flag of 1, 2, 4 or 8 bytes, naturally aligned, is one store.
 *
 * The record of a write with immediate. Its record (RDMANY_TAIL_WRITE) lies in the receive area its peer writes freely, so
 * "this message is a write with immediate, of this length" rests on what only an applied write leaves: the write's
 * last segment carries RDMANY_WIRE_RF_IMM, and when every segment of that request was applied (each checked on its own: in_req
 * still 1 at the last, never -1 after a refusal or a cut), its queue pair entry keeps the bytes applied (req_done,
 * never a field of the peer's header) and the peer session it was applied under, in a ring of as many as its channel
 * has credits (one more is refused, invalid request). A write with RDMANY_WIRE_RF_IMM refused, dropped (unreliable), cut, or of
 * an earlier session leaves nothing; one of length 0 is pushed only after the queue pair's own check (c: it allows
 * remote writes), as InfiniBand skips only the key's checks for it. The record's channel takes the oldest entry
 * (lb_rma_wimm_pop): none, a length other than the record's, or an entry of another session than the one the channel
 * read when it came up (rdmany_rma_ops.session) ends the channel. A queue pair's writes with immediate and their records
 * are in the same order at both ends (both in the order posted, the link in order), so the oldest entry is the
 * record's. The ring is made empty when its entry is made (lb_rma_qp_set), taken out (lb_rma_qp_del), and whenever the
 * peer session it served is over (lb_rma_session_end, and a session check that finds an entry of another session):
 * nothing applied for one process, or for a queue pair before its reset, completes a record of another.
 *
 * An atomic is executed in the applier, at its place among its queue pair's requests (it sees every earlier one and
 * every later one sees it), by one sequentially consistent CPU instruction on the word itself, through one function
 * that checks the word against its region and its alignment again (lb_rma_atomic): atomic against every other CPU
 * atomic on that word, from any queue pair, link, process or this host's own threads (IBV_ATOMIC_GLOB), never against
 * plain stores or writes. Nothing is ever resent on a link, so nothing is executed twice.
 *
 * Answers (acknowledgements, refusals, read data, atomic results) wait in a queue and leave at the end of a progress pass
 * (lb_rma_serve), never inside a receive or a burst's construction; read data only as far as the peer's window takes
 * it then, so that a requester that stops taking frames never holds this end's lock. A read's data is taken from the
 * region when it leaves, piece by piece, each piece checking that the region is still the one the read was taken
 * against.
 */

#define LB_RNAK_LOCAL   100              /* not on the wire: a read's destination went away here (IBV_WC_LOC_PROT_ERR) */

static unsigned lb_rk_hash(uint32_t key, unsigned cap)
{
	return (key * 2654435761u) & (cap - 1);
}

/* The key's entry, or NULL. Lock held. */
static struct lb_rkey *lb_rkey_find(struct lb_ep *t, uint32_t key)
{
	if (!t->rk_tab || !key)
		return NULL;
	for (unsigned i = lb_rk_hash(key, t->rk_cap);; i = (i + 1) & (t->rk_cap - 1)) {
		struct lb_rkey *k = t->rk_tab[i];
		if (!k || k->k.key == key)
			return k;
	}
}

static void lb_rkey_place(struct lb_rkey **tab, unsigned cap, struct lb_rkey *k)
{
	unsigned i = lb_rk_hash(k->k.key, cap);
	while (tab[i])
		i = (i + 1) & (cap - 1);
	tab[i] = k;
}

/* Remove the entry at slot i, moving back those of its run that may (open addressing, no tombstone). Lock held. */
static void lb_rkey_unlink(struct lb_ep *t, unsigned i)
{
	unsigned mask = t->rk_cap - 1, j = i;

	t->rk_tab[i] = NULL;
	for (;;) {
		j = (j + 1) & mask;
		struct lb_rkey *k = t->rk_tab[j];
		if (!k)
			break;
		unsigned h = lb_rk_hash(k->k.key, t->rk_cap);
		/* k may move to i unless its home lies cyclically in (i, j] */
		int stays = i <= j ? (h > i && h <= j) : (h > i || h <= j);
		if (!stays) {
			t->rk_tab[i] = k;
			t->rk_tab[j] = NULL;
			i = j;
		}
	}
	t->rk_n--;
}

/* The live entries, in no particular order (lock held). */
#define LB_RQP_EACH(t, q) for (struct lb_rqp *q = (t)->rq_live; q; q = q->live_next)

/* Queue pair `qpn`'s entry, or NULL: the one at the number's low 16 bits, if it holds that number. Safe without the
 * lock for the caller's own queue pair (see struct lb_rqp, struct lb_rqp_page). */
static struct lb_rqp *lb_rqp_find(struct lb_ep *t, uint32_t qpn)
{
	if (!qpn)
		return NULL;
	struct lb_rqp_page *pg = atomic_load_explicit(&t->rq_pages[(qpn >> 8) & 0xFF], memory_order_acquire);
	if (!pg)
		return NULL;
	struct lb_rqp *q = &pg->e[qpn & 0xFF];
	return atomic_load_explicit(&q->qpn, memory_order_acquire) == qpn ? q : NULL;
}

/* The writes with immediate an entry applied, made empty: none of them is ever taken (the take skips to the floor).
 * Safe while its channel takes one: the room stays what the channel's tail leaves, so nothing is written over an entry
 * being read. Lock held. */
static void lb_wimm_clear(struct lb_rqp *q)
{
	atomic_store_explicit(&q->wimm_floor, atomic_load_explicit(&q->wimm_head, memory_order_relaxed),
			      memory_order_release);
}

/* An entry that serves another session than the peer's established one (an earlier process's, or none now): what it
 * applied for that session goes (the ring of writes with immediate). Lock held. */
static void lb_rqp_stale(struct lb_ep *t, struct lb_rqp *q)
{
	if (q->session && q->session != t->peer_session)
		lb_wimm_clear(q);
}

/* How many queue pairs a peer may reach now: what arms the progress thread with the keys. Lock held. */
static void lb_rma_count(struct lb_ep *t)
{
	unsigned n = 0;
	LB_RQP_EACH(t, q)
		n += q->access && (q->state == RDMANY_RMA_QP_RTR || q->state == RDMANY_RMA_QP_RTS) &&
		     !atomic_load_explicit(&q->refused, memory_order_relaxed);
	atomic_store_explicit(&t->rma_armed_qps, n, memory_order_relaxed);
}

static int lb_rma_resp_add(struct lb_ep *t, const struct lb_rresp *r)
{
	if (t->resp_n == t->resp_cap)
		return -1;                      /* beyond what the limits allow: the caller gives the link up */
	t->resp[(t->resp_head + t->resp_n++) % t->resp_cap] = *r;
#ifdef RDMANY_TESTING
	t->resp[(t->resp_head + t->resp_n - 1) % t->resp_cap].at_ns = now_ns();
#endif
	return 0;
}

static const char *lb_rnak_words(int code)
{
	return code == RDMANY_WIRE_RNAK_ACCESS ? "remote access error" : code == RDMANY_WIRE_RNAK_QP_ERR ? "its queue pair is in the error state"
	       : code == RDMANY_WIRE_RNAK_OP ? "remote operational error" : "invalid request";
}

/* The responder refuses request `h` of queue pair `q` (see the section's head). A queue pair that is in the error
 * state already (RDMANY_WIRE_RNAK_QP_ERR: its application moved it there, its session ended) only answers and counts: its
 * failure is not the peer's request's doing, so no line and no word to a glue's policy, whose default would stop this
 * process for a peer that merely raced a normal teardown (ERR, drain, destroy), or chose to. Lock held. */
static void lb_rma_refuse(struct lb_ep *t, struct lb_rqp *q, const struct rdmany_wire_rop *h, int code, const char *why)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;
	struct lb_rresp r = { .qpn = q->qpn, .rseq = h->rseq, .kind = RDMANY_WIRE_RK_NAK, .code = (uint8_t)code };
	char words[224];

	t->st_rma_refused++;
	if (code == RDMANY_WIRE_RNAK_QP_ERR) {
		if (!q->rc || atomic_load_explicit(&q->refused, memory_order_relaxed))
			return;         /* answered once already: the rest is dropped */
		q->refused_rseq = h->rseq;
		atomic_store_explicit(&q->refused, code, memory_order_release);
		q->ack_owed = 0;
		lb_rma_count(t);
		if (lb_rma_resp_add(t, &r))
			lb_die(t, "more answers owed to the peer than its queue pairs may have");
		TBDBG(t, "queue pair %u, in the error state, refused a request of its peer (queue pair %u): answered, not told",
		      q->qpn, q->peer_qpn);
		return;
	}
	if (q->rc && atomic_load_explicit(&q->refused, memory_order_relaxed)) {
		/* refused already, and serving a read taken before that refusal whose region went away
		 * (lb_rma_serve_read): no second NAK, line or word to the policy; nothing after this read is answered
		 * either (lb_rma_answers), and the requester flushes it when the first NAK comes */
		if ((int32_t)(h->rseq - q->refused_rseq) < 0)
			q->refused_rseq = h->rseq;
		return;
	}
	if (!q->rc && ++q->uc_refused < LB_RMA_UC_REFUSALS) {
		if (!q->said++)
			fprintf(stderr, "rdmany: queue pair %u (unreliable) dropped a request of its peer (queue pair %u): %s (key "
				"0x%x, address 0x%llx, %u bytes); later ones are dropped likewise, without a line, up to the %uth, "
				"which fails the queue pair\n", q->qpn, q->peer_qpn, why, h->rkey, (unsigned long long)h->raddr,
				h->kind == RDMANY_WIRE_RK_WRITE ? h->len : h->total, LB_RMA_UC_REFUSALS);
		return;
	}
	/* first: nothing more of this queue pair's peer is applied, whoever looks next */
	q->refused_rseq = h->rseq;
	atomic_store_explicit(&q->refused, code, memory_order_release);
	atomic_fetch_add_explicit(&t->rma_events, 1, memory_order_release);
	q->ack_owed = 0;
	lb_rma_count(t);
	if (q->rc && lb_rma_resp_add(t, &r)) {        /* (an unreliable queue pair answers nothing) */
		lb_die(t, "more answers owed to the peer than its queue pairs may have");
		return;
	}
	fprintf(stderr, "rdmany: queue pair %u refused a request of its peer (queue pair %u): %s (key 0x%x, address 0x%llx, "
		"%u bytes): %s; the queue pair fails%s\n", q->qpn, q->peer_qpn, why, h->rkey, (unsigned long long)h->raddr,
		h->kind == RDMANY_WIRE_RK_WRITE ? h->len : h->total, lb_rnak_words(code),
		q->rc ? "" : " (unreliable: its peer's requests refused that many times; no peer may guess keys without end)");
	/* IBV_EVENT_QP_ACCESS_ERR on this queue pair (code RDMANY_WIRE_RNAK_ACCESS): to be raised here through rdmany_qp_event_hook
	 * (glue.h, agent B's), once it exists */
	if (hook) {
		/* told once the NAK has left (lb_rma_serve): a policy that stops the process stops it after its peer has
		 * learnt why */
		snprintf(words, sizeof(words), "a request of its peer was refused (%s: %s)%s", lb_rnak_words(code), why,
			 q->rc ? "" : ", the last of too many on an unreliable queue pair");
		memcpy(q->hook_why, words, sizeof(words));
		q->hook_owed = 1;
		t->rma_pend = 1;
	}
}

/* Refusals whose NAK has left: a glue's policy is told now (it may end the process here). Lock held. */
static void lb_rma_tell(struct lb_ep *t)
{
	void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;

	LB_RQP_EACH(t, q) {
		if (!q->hook_owed)
			continue;
		for (unsigned j = 0; j < t->resp_n; j++)
			if (t->resp[(t->resp_head + j) % t->resp_cap].qpn == q->qpn)
				goto next;      /* its answers (the NAK among them) have not all left */
		q->hook_owed = 0;
		if (hook)
			hook(q->qpn, q->peer_qpn, 0, q->hook_why);
	next:;
	}
}

/* The peer's session ended (lb_peer_reset: a new session's hello, its goodbye, the link given up, the peer taken for
 * lost): every queue pair entry that served it applies nothing more, whatever the verbs layer does next, and what was
 * owed to it is dropped. An entry made before any session was established keeps waiting for the next one. Lock
 * held. */
static void lb_rma_session_end(struct lb_ep *t)
{
	int any = 0;

	LB_RQP_EACH(t, q) {
		q->ack_owed = 0;
		if (q->hook_owed) {
			/* its NAK will never leave: the policy is told now */
			void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;
			q->hook_owed = 0;
			if (hook)
				hook(q->qpn, q->peer_qpn, 0, q->hook_why);
		}
		if (!q->session)
			continue;
		if (!atomic_load_explicit(&q->refused, memory_order_relaxed))
			atomic_store_explicit(&q->refused, RDMANY_WIRE_RNAK_QP_ERR, memory_order_release);
		lb_wimm_clear(q);       /* what it applied for that session completes nothing of another */
		any = 1;
	}
	t->resp_n = 0;
	t->resp_head = 0;
	t->rma_sessions++;
	t->rma_used = 0;
	t->rop_have = 0;
	t->op_rma = 0;
	t->cur_qp = NULL;
	t->cur_key = NULL;
	t->wr_dst = NULL;
	t->wr_tail_dst = NULL;
	t->at_dst = NULL;
	t->sc_rd = NULL;
	if (any) {
		atomic_fetch_add_explicit(&t->rma_events, 1, memory_order_release);
		lb_rma_count(t);
	}
}

/* A peer session is established: entries made while none was serve it. Lock held. */
static void lb_rma_session_start(struct lb_ep *t)
{
	t->rma_left = 0;
	LB_RQP_EACH(t, q)
		if (!q->session)
			q->session = t->peer_session;
}

#ifdef RDMANY_TESTING
/* The suite's builds: RDMANY_TEST_CLOSED_NO_RECHECK=1, the header not read again under the lock (closed-race's run
 * that must fail); RDMANY_TEST_CLOSED_FULL_END=1, the full end of the session called (lb_rma_session_end: the stream's
 * one-sided state reset too; closed-split's run that must fail); RDMANY_TEST_CLOSED_PAUSE_MS=<ms>, a pause before
 * the lock, so that a hello can be taken between the transport's read and this one (closed-race). */
static long lb_test_closed(const char *name)
{
	const char *v = getenv(name);

	return v && *v ? strtol(v, NULL, 0) : 0;
}
#endif

/* The peer's header in this end's receive area reads closed, its magic intact. Lock held. */
static int lb_header_closed(const struct lb_ep *t)
{
	if (!t->area || t->area_len < RDMANY_BLOCK_SIZE)
		return 0;
	return __atomic_load_n((const uint32_t *)(const void *)(t->area + RDMANY_HDR_MAGIC), __ATOMIC_ACQUIRE) ==
	       RDMANY_HDR_MAGIC_VALUE &&
	       __atomic_load_n((const uint32_t *)(const void *)(t->area + RDMANY_HDR_STATE), __ATOMIC_ACQUIRE) == RDMANY_STATE_CLOSED;
}

/* The refusal of lb_rma_peer_closed, also run between two frames of a one-sided payload by the split row's hook
 * (lb_test_closed_in_payload, RDMANY_TEST_CLOSED_IN_PAYLOAD). Lock held. */
static void lb_rma_closed_refuse(struct lb_ep *t)
{
	int any = 0;

#ifdef RDMANY_TESTING
	if (lb_test_closed("RDMANY_TEST_CLOSED_FULL_END")) {
		lb_rma_session_end(t);  /* (tests only: the first design, which reset the stream's one-sided state) */
		t->rma_left = 1;
		return;
	}
#endif
	LB_RQP_EACH(t, q) {
		if (!q->session)
			continue;       /* made since: it waits for the next session */
		q->ack_owed = 0;
		if (q->hook_owed) {
			void (*hook)(uint32_t, uint32_t, unsigned int, const char *) = rdmany_qp_failed_hook;
			q->hook_owed = 0;
			if (hook)
				hook(q->qpn, q->peer_qpn, 0, q->hook_why);
		}
		if (!atomic_load_explicit(&q->refused, memory_order_relaxed))
			atomic_store_explicit(&q->refused, RDMANY_WIRE_RNAK_QP_ERR, memory_order_release);
		lb_wimm_clear(q);
		any = 1;
	}
	t->rma_left = 1;
	if (any) {
		atomic_fetch_add_explicit(&t->rma_events, 1, memory_order_release);
		lb_rma_count(t);
	}
}

#ifdef RDMANY_TESTING
static _Atomic unsigned lb_g_closed_acted, lb_g_closed_declined;       /* rdmany_debug_rma_closed */
#endif

/* rdmany_rma_ops.peer_closed (backend.h): the transport read the peer's header as closed. The full end of the session
 * (lb_rma_session_end) is not called here: it also resets the stream's one-sided state, which is right inside
 * lb_peer_reset, where the stream starts over, and wrong between two frames of a payload (the review's Round 30, A).
 * Only the entries are refused, and new ones take no session until the next one is established. */
static void lb_rma_peer_closed(struct rdmany_link_ep *ep)
{
	struct lb_ep *t = (struct lb_ep *)ep;

#ifdef RDMANY_TESTING
	long pause = lb_test_closed("RDMANY_TEST_CLOSED_PAUSE_MS");
	if (pause > 0) {
		struct timespec nap = { pause / 1000, (pause % 1000) * 1000000L };
		nanosleep(&nap, NULL);
	}
#endif
	if (lb_lock(t))
		return;
	/* read again under the lock under which a hello of another process voids it (lb_rx_hello, lb_void_header): a
	 * header that still reads closed, its magic intact, is the session the link holds or an earlier dead one's */
	int closed = lb_header_closed(t);
#ifdef RDMANY_TESTING
	if (lb_test_closed("RDMANY_TEST_CLOSED_NO_RECHECK"))
		closed = 1;     /* (tests only: as if the transport's read stood) */
#endif
	if (closed && t->established) {
		TBDBG(t, "the peer's header reads closed: the one-sided entries of its session are refused, and those made "
		      "until the next session take none");
		lb_rma_closed_refuse(t);
	}
#ifdef RDMANY_TESTING
	atomic_fetch_add_explicit(closed && t->established ? &lb_g_closed_acted : &lb_g_closed_declined, 1,
				  memory_order_relaxed);
#endif
	lb_unlock(t);
}

#ifdef RDMANY_TESTING
/* Tests only: how many times lb_rma_peer_closed acted, and declined (its second read under the lock found the header
 * no longer closed, or the link not established): closed-race asserts that it declined. 0. */
int rdmany_debug_rma_closed(unsigned *acted, unsigned *declined);
int rdmany_debug_rma_closed(unsigned *acted, unsigned *declined)
{
	*acted = atomic_load_explicit(&lb_g_closed_acted, memory_order_relaxed);
	*declined = atomic_load_explicit(&lb_g_closed_declined, memory_order_relaxed);
	return 0;
}
#endif

/*
 * A peer's one-sided write lands in caller memory that the application may poll while it lands (FastReduce's flags,
 * NCCL's LL128 lines, whose flag is the last 8 bytes of each 128-byte line). As a NIC's DMA does, its bytes become
 * visible to another core in ascending address order: never a later byte before an earlier one. memcpy keeps no such
 * order (glibc stores a block's first and last vectors after its middle; rep movsb and non-temporal stores order
 * nothing for another core): a reader polling a line's last word saw it before the line's other bytes
 * (os-ll128-order: thousands of torn lines in 1.5 million). So:
 *   x86-64: ordinary temporal stores, in ascending order, a compiler barrier between them; x86 shows a core's stores
 *     to the others in program order. The loads are made first, 128 bytes at a time (their order does not matter, and
 *     batching them avoids the false load-after-store stalls of 4 KiB aliasing between frame and region): AVX2 when
 *     the processor has it (chosen once), SSE2 otherwise. Nothing non-temporal.
 *     Measured on an AMD host (Zen 5) against glibc's memcpy: within noise from 64 KiB to 1 MiB (0.99 to 1.03), 0.86
 *     to 1.2 at 4 KiB (the size of a frame's piece) in a loaded machine. Always.
 *   arm64 and others: a store-release (stlr) for every 8 bytes, which no earlier store may pass (ordinary stores are
 *     not ordered for another core there), with 64 bytes loaded first; bytes before the first 8-byte boundary and
 *     after the last one are release stores too. On an M1 it keeps 0.60 of memcpy from 4 KiB to 1 MiB, and at the
 *     4 KiB frame piece the applier would near a full core at the cable's rate: memcpy stays the default there, and
 *     RDMANY_LINK_ORDERED=1 chooses this copy (docs, section 22: the limit and the switch).
 * Only here: what the application learns of by a completion (a receive, a read's data) is copied with memcpy.
 */
#if defined(__x86_64__)
#define LB_ORDER() __asm__ volatile("" ::: "memory")

/* fewer than 16 bytes, in ascending order */
static inline void lb_copy_ordered_small(uint8_t *dst, const uint8_t *src, size_t n)
{
	if (n & 8) {
		uint64_t v;
		memcpy(&v, src, 8);
		memcpy(dst, &v, 8);
		LB_ORDER();
		dst += 8;
		src += 8;
	}
	if (n & 4) {
		uint32_t v;
		memcpy(&v, src, 4);
		memcpy(dst, &v, 4);
		LB_ORDER();
		dst += 4;
		src += 4;
	}
	if (n & 2) {
		uint16_t v;
		memcpy(&v, src, 2);
		memcpy(dst, &v, 2);
		LB_ORDER();
		dst += 2;
		src += 2;
	}
	if (n & 1)
		*dst = *src;
}

#define LB_ST16(o) do { _mm_storeu_si128((__m128i *)(void *)(dst + i + (o)), x##o); LB_ORDER(); } while (0)
static void lb_copy_ordered_sse2(uint8_t *dst, const uint8_t *src, size_t n)
{
	size_t i = 0;

	for (; i + 128 <= n; i += 128) {
		const __m128i *s = (const __m128i *)(const void *)(src + i);
		__m128i x0 = _mm_loadu_si128(s), x16 = _mm_loadu_si128(s + 1), x32 = _mm_loadu_si128(s + 2),
			x48 = _mm_loadu_si128(s + 3), x64 = _mm_loadu_si128(s + 4), x80 = _mm_loadu_si128(s + 5),
			x96 = _mm_loadu_si128(s + 6), x112 = _mm_loadu_si128(s + 7);
		LB_ST16(0); LB_ST16(16); LB_ST16(32); LB_ST16(48); LB_ST16(64); LB_ST16(80); LB_ST16(96); LB_ST16(112);
	}
	for (; i + 16 <= n; i += 16) {
		__m128i x0 = _mm_loadu_si128((const __m128i *)(const void *)(src + i));
		LB_ST16(0);
	}
	lb_copy_ordered_small(dst + i, src + i, n - i);
}

#define LB_ST32(o) do { _mm256_storeu_si256((__m256i *)(void *)(dst + i + (o)), y##o); LB_ORDER(); } while (0)
__attribute__((target("avx2"))) static void lb_copy_ordered_avx2(uint8_t *dst, const uint8_t *src, size_t n)
{
	size_t i = 0;

	for (; i + 128 <= n; i += 128) {
		const __m256i *s = (const __m256i *)(const void *)(src + i);
		__m256i y0 = _mm256_loadu_si256(s), y32 = _mm256_loadu_si256(s + 1), y64 = _mm256_loadu_si256(s + 2),
			y96 = _mm256_loadu_si256(s + 3);
		LB_ST32(0); LB_ST32(32); LB_ST32(64); LB_ST32(96);
	}
	_mm256_zeroupper();
	lb_copy_ordered_sse2(dst + i, src + i, n - i);
}

static void lb_copy_ordered(uint8_t *dst, const uint8_t *src, size_t n)
{
	static int avx2 = -1;                   /* chosen once (a race only chooses the same twice) */
	int a = __atomic_load_n(&avx2, __ATOMIC_RELAXED);

	if (a < 0) {
		a = __builtin_cpu_supports("avx2") ? 1 : 0;
		__atomic_store_n(&avx2, a, __ATOMIC_RELAXED);
	}
	if (a)
		lb_copy_ordered_avx2(dst, src, n);
	else
		lb_copy_ordered_sse2(dst, src, n);
}
#else
static void lb_copy_ordered(uint8_t *dst, const uint8_t *src, size_t n)
{
	size_t i = 0;

	while (i < n && ((uintptr_t)(dst + i) & 7)) {
		__atomic_store_n(dst + i, src[i], __ATOMIC_RELEASE);
		i++;
	}
	for (; i + 64 <= n; i += 64) {
		uint64_t v[8];
		memcpy(v, src + i, 64);
		for (int k = 0; k < 8; k++)
			__atomic_store_n((uint64_t *)(void *)(dst + i + 8 * k), v[k], __ATOMIC_RELEASE);
	}
	for (; i + 8 <= n; i += 8) {
		uint64_t v;
		memcpy(&v, src + i, 8);
		__atomic_store_n((uint64_t *)(void *)(dst + i), v, __ATOMIC_RELEASE);
	}
	for (; i < n; i++)
		__atomic_store_n(dst + i, src[i], __ATOMIC_RELEASE);
}
#endif

/* The only store of a one-sided write: its destination is checked against its region once more, apart from the
 * checks that chose it; its bytes land in ascending address order (lb_copy_ordered) on x86-64 always, elsewhere with
 * RDMANY_LINK_ORDERED=1. 0, or -1: the link is given up and nothing was stored. Lock held. */
static int lb_rma_store(struct lb_ep *t, const struct lb_rkey *k, uint8_t *dst, const uint8_t *src, size_t n)
{
	if (!k || dst < k->k.va || n > k->k.len || (uint64_t)(dst - k->k.va) > k->k.len - n) {
		lb_die(t, "a one-sided store outside its region was stopped (a check of this library failed)");
		return -1;
	}
#if defined(__x86_64__)
	lb_copy_ordered(dst, src, n);
#else
	if (t->ordered)
		lb_copy_ordered(dst, src, n);
	else
		memcpy(dst, src, n);
#endif
	return 0;
}

/* A write's last bytes (1 to 8), after the rest: one store of their width when they are a naturally aligned word,
 * otherwise in order with the last byte last. Lock held. */
static void lb_rma_store_tail(struct lb_ep *t, const struct lb_rkey *k, uint8_t *dst, const uint8_t *src, unsigned n)
{
	if (!k || dst < k->k.va || n > k->k.len || (uint64_t)(dst - k->k.va) > k->k.len - n) {
		lb_die(t, "a one-sided store outside its region was stopped (a check of this library failed)");
		return;
	}
	if (n == 8 && !((uintptr_t)dst & 7)) {
		uint64_t v;
		memcpy(&v, src, 8);
		__atomic_store_n((uint64_t *)(void *)dst, v, __ATOMIC_RELEASE);
	} else if (n == 4 && !((uintptr_t)dst & 3)) {
		uint32_t v;
		memcpy(&v, src, 4);
		__atomic_store_n((uint32_t *)(void *)dst, v, __ATOMIC_RELEASE);
	} else if (n == 2 && !((uintptr_t)dst & 1)) {
		uint16_t v;
		memcpy(&v, src, 2);
		__atomic_store_n((uint16_t *)(void *)dst, v, __ATOMIC_RELEASE);
	} else {
		memcpy(dst, src, n - 1);
		__atomic_store_n(dst + n - 1, src[n - 1], __ATOMIC_RELEASE);
	}
}

/* The only execution of an atomic: its word is checked against its region once more, and its alignment, apart from
 * the checks that chose it; then one sequentially consistent CPU instruction on the word itself (never a copy), which
 * is atomic against every other CPU atomic on it, whatever made it. The value found goes to *found. 0, or -1: the
 * link is given up and nothing was done. Lock held. */
static int lb_rma_atomic(struct lb_ep *t, const struct lb_rkey *k, uint8_t *dst, unsigned kind, uint64_t a, uint64_t b,
			 uint64_t *found)
{
	_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "the wire's integers are little-endian: this host's must be");
	if (!k || dst < k->k.va || k->k.len < 8 || (uint64_t)(dst - k->k.va) > k->k.len - 8 || ((uintptr_t)dst & 7)) {
		lb_die(t, "a one-sided atomic outside its region was stopped (a check of this library failed)");
		return -1;
	}
	uint64_t *w = (uint64_t *)(void *)dst;
	if (kind == RDMANY_WIRE_RK_FADD) {
		*found = __atomic_fetch_add(w, a, __ATOMIC_SEQ_CST);
	} else {
		uint64_t expected = a;
		__atomic_compare_exchange_n(w, &expected, b, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
		*found = expected;      /* a when it was equal (and b is there now), else what was there */
	}
	return 0;
}

/* A request's header was taken: the checks (see the section's head) and where its data goes. Lock held. */
static void lb_rma_req_begin(struct lb_ep *t, const struct rdmany_wire_rop *h)
{
	struct lb_rqp *q = lb_rqp_find(t, h->dst_qpn);
	unsigned first = h->flags & RDMANY_WIRE_RF_FIRST, last = h->flags & RDMANY_WIRE_RF_LAST;
	int atomic = h->kind == RDMANY_WIRE_RK_CSWAP || h->kind == RDMANY_WIRE_RK_FADD;
	unsigned need = h->kind == RDMANY_WIRE_RK_READ ? RDMANY_RMA_A_READ : atomic ? RDMANY_RMA_A_ATOMIC : RDMANY_RMA_A_WRITE;
	const char *why = NULL;
	struct lb_rkey *k = NULL;
	uint8_t *va = NULL;
	int code = 0;

	/* a. the queue pair */
	if (!q || q->session != t->peer_session || q->peer_qpn != h->src_qpn || atomic_load_explicit(&q->refused, memory_order_relaxed)) {
		/* not this session's, or refused already: its data is dropped */
		if (q)
			lb_rqp_stale(t, q);
		if (!t->st_rma_dropped++)
			TBDBG(t, "a one-sided request for queue pair %u from queue pair %u dropped (%s)", h->dst_qpn, h->src_qpn,
			      !q ? "no such queue pair here" : q->session != t->peer_session ? "its queue pair served an earlier "
			      "session" : q->peer_qpn != h->src_qpn ? "not its queue pair's peer" : "its queue pair refused one already");
		return;
	}
	if (q->state != RDMANY_RMA_QP_RTR && q->state != RDMANY_RMA_QP_RTS) {
		if (q->rc && q->state == RDMANY_RMA_QP_ERR)
			lb_rma_refuse(t, q, h, RDMANY_WIRE_RNAK_QP_ERR, "the queue pair is in the error state");
		t->st_rma_dropped++;
		return;
	}
	if (!q->rc && q->in_req == -1) {
		/* an unreliable queue pair that dropped a request: the rest of that request goes too */
		if (h->rseq == q->req_rseq && !first) {
			t->st_rma_dropped++;
			return;
		}
		q->in_req = 0;
	}
	/* b. its shape */
	if (h->kind == RDMANY_WIRE_RK_WRITE) {
		if (h->total > 0x7FFFFFFFu)
			why = "a write longer than 2^31 - 1 bytes";
	} else if (h->kind == RDMANY_WIRE_RK_READ) {
		if (!q->rc)
			why = "a read on an unreliable queue pair";
		else if (h->len || !first || !last || h->total > 0x7FFFFFFFu)
			why = "a malformed read";
		else if (q->reads_in >= (q->max_dest_rd ? q->max_dest_rd : 1))
			why = "more reads at once than its max_dest_rd_atomic";
	} else if (atomic) {
		/* before anything about the key: a misaligned address or a wrong size says nothing of the key (B4) */
		if (!t->atomic_on)
			why = "an atomic, which this end did not announce (RDMANY_ATOMIC=0)";
		else if (!q->rc)
			why = "an atomic on an unreliable queue pair";
		else if (h->len != RDMANY_WIRE_ATOMIC_OPS || h->total != 8 || !first || !last || (h->flags & RDMANY_WIRE_RF_IMM))
			why = "a malformed atomic";
		else if (h->raddr & 7)
			why = "an atomic on an address that is not a multiple of 8";
		else if (q->reads_in >= (q->max_dest_rd ? q->max_dest_rd : 1))
			why = "more reads and atomics at once than its max_dest_rd_atomic";
	} else {
		why = "a request of an unknown kind";
	}
	if (!why && (h->flags & RDMANY_WIRE_RF_IMM) && (h->kind != RDMANY_WIRE_RK_WRITE || !last))
		why = "an immediate-data flag on what is not a write's last segment";
	if (!why) {
		if (first) {
			if (h->rseq != q->next_rseq)
				why = (int32_t)(h->rseq - q->next_rseq) < 0 ? "a request number already applied" :
					"a request number out of order";
		} else if (q->in_req != 1 || h->rseq != q->req_rseq || h->total != q->req_total ||
			   h->raddr != q->req_raddr + q->req_done) {
			why = "a segment that does not follow its request";
		}
	}
	if (!why && h->kind == RDMANY_WIRE_RK_WRITE) {
		uint32_t done = first ? 0 : q->req_done;
		if (h->len > h->total - done || (last && done + h->len != h->total) || (!last && !h->len))
			why = "segments that do not add up to their request";
	}
	if (why)
		code = RDMANY_WIRE_RNAK_INV_REQ;
	/* c. what the queue pair allows */
	if (!code && !(q->access & need)) {
		why = need == RDMANY_RMA_A_READ ? "the queue pair does not allow remote reads" : need == RDMANY_RMA_A_ATOMIC ?
		      "the queue pair does not allow remote atomics" : "the queue pair does not allow remote writes";
		code = RDMANY_WIRE_RNAK_ACCESS;
	}
	/* d. a request of no length: nothing more is looked at (a write with immediate of no length too: its entry is
	 * pushed only once c has passed) */
	if (!code && h->total) {
		/* e, f. the key */
		k = lb_rkey_find(t, h->rkey);
		uint64_t n = h->kind == RDMANY_WIRE_RK_READ || atomic ? h->total : h->len;
		if (!k) {
			why = "no region of this end has that key";
		} else if (!(k->k.access & need)) {
			why = need == RDMANY_RMA_A_READ ? "the region does not allow remote reads" : need == RDMANY_RMA_A_ATOMIC ?
			      "the region does not allow remote atomics" : "the region does not allow remote writes";
		} else if (k->k.pd != q->pd) {
			why = "the region is in another protection domain than the queue pair";
		} else if (h->raddr < k->k.iova || n > k->k.len || h->raddr - k->k.iova > k->k.len - n) {
			/* g. the bounds */
			why = "outside the region";
		} else {
			va = k->k.va + (h->raddr - k->k.iova);  /* h. */
			if (atomic && ((uintptr_t)va & 7)) {
				/* aligned as the peer names it, not in this host's memory (an iova not congruent to the
				 * address modulo 8): the word cannot be one CPU atomic */
				why = "an atomic on a word that is not 8-byte aligned in this host's memory";
				code = RDMANY_WIRE_RNAK_INV_REQ;
				va = NULL;
			}
		}
		if (!va && !code)
			code = RDMANY_WIRE_RNAK_ACCESS;
	}
	if (code) {
		lb_rma_refuse(t, q, h, code, why);
		if (!q->rc) {
			/* the request is dropped and the queue pair goes on: the next request is the next number */
			q->in_req = -1;
			q->req_rseq = h->rseq;
			q->next_rseq = h->rseq + 1;
		}
		return;
	}
	t->cur_qp = q;
	if (first) {
		q->in_req = 1;
		q->req_rseq = h->rseq;
		q->req_total = h->total;
		q->req_raddr = h->raddr;
		q->req_done = 0;
	}
	if (h->kind == RDMANY_WIRE_RK_WRITE) {
		t->cur_key = k;
		t->wr_dst = va;
		t->wr_body = h->len;
		if (last && h->len) {
			/* its last bytes, [max(start, end - 8), end) of this last segment, after the rest */
			uint64_t end = h->raddr + h->len;
			unsigned tail = h->len < 8 ? h->len : 8;
			t->wr_tail_len = tail;
			t->wr_tail_have = 0;
			t->wr_body = h->len - tail;
			t->wr_tail_dst = va + (end - tail - h->raddr);
		}
		q->req_done += h->len;
	} else if (atomic) {
		t->cur_key = k;
		t->at_dst = va;
		t->at_have = 0;
	} else if (h->kind == RDMANY_WIRE_RK_READ) {
		struct lb_rresp r = { .qpn = q->qpn, .rseq = h->rseq, .kind = RDMANY_WIRE_RK_RDATA, .key = h->total ? k->k.key : 0,
				      .kgen = h->total ? k->gen : 0, .raddr = h->raddr, .total = h->total };
		if (lb_rma_resp_add(t, &r)) {
			lb_die(t, "more answers owed to the peer than its queue pairs may have");
			return;
		}
		q->reads_in++;
		t->st_rma_req++;
	}
}

/* The queue pair has failed, as a requester sees it: its peer refused one of its requests (or a read's destination went
 * away here: LB_RNAK_LOCAL), it refused one of its peer's, or it is in the error state (its application's word, or the
 * engine's). Its reads and atomics still to answer completed in error, or will: their buffers are the application's
 * again. Lock held. */
static int lb_rqp_failed(const struct lb_rqp *q)
{
	return atomic_load_explicit(&q->nak, memory_order_relaxed) || atomic_load_explicit(&q->refused, memory_order_relaxed) ||
	       q->state == RDMANY_RMA_QP_ERR;
}

/* The write under way loses its region (its removal, lb_rma_key_del): the rest of it lands nowhere and the request is
 * refused, its requester learns it. On an unreliable queue pair, which goes on after a refusal, the rest of that
 * request is dropped as at any refusal in the middle of one (lb_rma_req_begin): its later segments, which may name
 * other keys, land nothing, and the request is never taken for applied (a write with immediate leaves no entry for
 * its record). Lock held. */
static void lb_rma_cut(struct lb_ep *t)
{
	struct lb_rqp *q = t->cur_qp;

	t->wr_dst = NULL;
	t->wr_tail_dst = NULL;
	t->cur_key = NULL;
	if (q && t->cur.type == RDMANY_WIRE_OP_RREQ) {
		lb_rma_refuse(t, q, &t->cur, RDMANY_WIRE_RNAK_ACCESS, "the region was deregistered while a write into it was under way");
		if (!q->rc) {
			q->in_req = -1;
			q->req_rseq = t->cur.rseq;
			q->next_rseq = t->cur.rseq + 1;
		}
	}
	t->cur_qp = NULL;
}

#ifdef RDMANY_TESTING
/* Tests only (RDMANY_TEST_RMA_CUT_AT): the region of the write under way is removed now, as lb_rma_key_del removes it
 * when a deregistration races the write. Lock held. */
static void lb_test_cut(struct lb_ep *t)
{
	struct lb_rkey *k = t->cur_key;

	for (unsigned i = lb_rk_hash(k->k.key, t->rk_cap); t->rk_tab[i]; i = (i + 1) & (t->rk_cap - 1))
		if (t->rk_tab[i] == k) {
			lb_rkey_unlink(t, i);
			break;
		}
	lb_rma_cut(t);
	free(k);
}
#endif

/* Bytes of a one-sided operation's data. Lock held. */
#ifdef RDMANY_TESTING
/* RDMANY_TEST_RMA_DATA_AFTER_FAIL=1 (the suite's builds only): read data and an atomic's value stored even once their
 * queue pair has failed, as before the protection review's M3 (rma-late-answer-*-stored-is-caught must fail). */
static int lb_test_rma_data_after_fail(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, getenv("RDMANY_TEST_RMA_DATA_AFTER_FAIL") &&
				      atoi(getenv("RDMANY_TEST_RMA_DATA_AFTER_FAIL")), memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
}
#endif

static void lb_rma_data(struct lb_ep *t, const uint8_t *src, uint32_t n)
{
	if (t->cur.type == RDMANY_WIRE_OP_RREQ) {
		if (t->cur.kind == RDMANY_WIRE_RK_CSWAP || t->cur.kind == RDMANY_WIRE_RK_FADD) {
			uint32_t c = RDMANY_WIRE_ATOMIC_OPS - t->at_have < n ? RDMANY_WIRE_ATOMIC_OPS - t->at_have : n;
			memcpy(t->at_ops + t->at_have, src, c);
			t->at_have += c;
			return;
		}
		if (t->cur.kind != RDMANY_WIRE_RK_WRITE)
			return;
		uint32_t b = n < t->wr_body ? n : t->wr_body;
		if (b && t->wr_dst) {
			if (lb_rma_store(t, t->cur_key, t->wr_dst, src, b))
				return;
			t->wr_dst += b;
		}
		t->wr_body -= b;
		if (n > b && t->wr_tail_have + (n - b) <= t->wr_tail_len) {
			memcpy(t->wr_tail + t->wr_tail_have, src + b, n - b);
			t->wr_tail_have += n - b;
		}
#ifdef RDMANY_TESTING
		if (t->cut_at && b && t->cur_key && (t->cut_seen += b) >= t->cut_at) {
			t->cut_at = 0;
			lb_test_cut(t);
		}
#endif
		return;
	}
	/* read data, into the read's buffers in order; none once its queue pair has failed (protection review, M3): the
	 * read completed in error, or will (lb_rma_end), and the application may have its buffer in use again. Counted
	 * all the same, so that its frames still match and it leaves the queue at its last. */
	struct lb_rread *r = t->sc_rd;
	if (!r)
		return;
	r->got += n;
	if (lb_rqp_failed(t->cur_qp)) {
#ifdef RDMANY_TESTING
		if (!lb_test_rma_data_after_fail())
#endif
		return;
	}
	while (n && !r->lost && t->sc_i < r->niov) {
		struct rdmany_iov *v = &r->iov[t->sc_i];
		size_t c = v->len - t->sc_off < n ? v->len - t->sc_off : n;
		memcpy((uint8_t *)v->base + t->sc_off, src, c);
		src += c;
		n -= (uint32_t)c;
		t->sc_off += c;
		if (t->sc_off == v->len) {
			t->sc_i++;
			t->sc_off = 0;
		}
	}
}

/* The end of a one-sided operation's data. Lock held. */
static void lb_rma_end(struct lb_ep *t)
{
	const struct rdmany_wire_rop *h = &t->cur;
	struct lb_rqp *q = t->cur_qp;

	t->op_rma = 0;
	t->cur_qp = NULL;
	if (!q)
		return;
	if (h->type == RDMANY_WIRE_OP_RRSP) {
		struct lb_rread *r = t->sc_rd;
		t->sc_rd = NULL;
		if (!r || !(h->flags & RDMANY_WIRE_RF_LAST))
			return;
		/* its queue pair failed before its last bytes came: its data was not stored (lb_rma_data), so it is not in
		 * place and never completes as a success; the verbs layer fails it with its queue pair */
		int failed = lb_rqp_failed(q);
		if (r->lost && !atomic_load_explicit(&q->nak, memory_order_relaxed)) {
			atomic_store_explicit(&q->nak_rseq, r->rseq, memory_order_relaxed);
			atomic_store_explicit(&q->nak, LB_RNAK_LOCAL, memory_order_release);
			atomic_fetch_add_explicit(&t->rma_events, 1, memory_order_release);
		}
		if (!failed)
			atomic_store_explicit(&q->done, r->rseq, memory_order_release);   /* its data is in place */
		q->rd_head = (q->rd_head + 1) % LB_RMA_RD;
		q->rd_count--;
		return;
	}
	if (atomic_load_explicit(&q->refused, memory_order_relaxed))
		return;                         /* refused under way (its region went away, or its peer's header read
						 * closed: lb_rma_peer_closed): its last bytes, its record and its
						 * acknowledgement are not applied */
	if (h->kind == RDMANY_WIRE_RK_WRITE && h->len) {
		rdmany_arch_fence();               /* the rest of the write is visible before its last bytes */
		if (t->wr_tail_len && t->wr_tail_dst) {
			if (t->wr_tail_have != t->wr_tail_len) {
				lb_die(t, "a write whose last bytes did not come");
				return;
			}
			lb_rma_store_tail(t, t->cur_key, t->wr_tail_dst, t->wr_tail, t->wr_tail_len);
			rdmany_arch_fence();       /* and before anything that comes after it on the queue pair */
		}
	}
	if ((h->kind == RDMANY_WIRE_RK_CSWAP || h->kind == RDMANY_WIRE_RK_FADD) && t->at_dst) {
		/* executed here, at its place among the queue pair's requests: it sees every earlier one, every later one
		 * sees it */
		uint64_t a, b, found;
		struct lb_rresp r = { .qpn = q->qpn, .rseq = h->rseq, .kind = RDMANY_WIRE_RK_ARES };
		uint8_t *dst = t->at_dst;
		t->at_dst = NULL;
		if (t->at_have != RDMANY_WIRE_ATOMIC_OPS) {
			lb_die(t, "an atomic whose operands did not come");
			return;
		}
		memcpy(&a, t->at_ops, 8);
		memcpy(&b, t->at_ops + 8, 8);
		if (lb_rma_atomic(t, t->cur_key, dst, h->kind, a, b, &found))
			return;
		r.val = found;
		if (lb_rma_resp_add(t, &r)) {
			lb_die(t, "more answers owed to the peer than its queue pairs may have");
			return;
		}
		q->reads_in++;
		t->st_rma_req++;
		t->st_rma_atomic++;
	}
	t->wr_tail_len = 0;
	t->wr_tail_dst = NULL;
	t->wr_dst = NULL;
	t->cur_key = NULL;
	if (!(h->flags & RDMANY_WIRE_RF_LAST))
		return;
	/* the request is applied: every segment of it, each checked (a refusal or a cut in the middle of it made in_req -1
	 * and dropped the rest, this last segment included, so that this is never reached for it) */
	int whole = q->in_req == 1 && q->req_done == q->req_total;
	q->in_req = 0;
	q->next_rseq = h->rseq + 1;
	if (h->kind == RDMANY_WIRE_RK_WRITE)
		t->st_rma_req++;
	if ((h->flags & RDMANY_WIRE_RF_IMM) && h->kind == RDMANY_WIRE_RK_WRITE) {
		/* a record with an immediate follows this write (section's head, "The record of a write with immediate"):
		 * its entry, the bytes applied, under the session this queue pair serves (check a: the peer's) */
		uint32_t head = atomic_load_explicit(&q->wimm_head, memory_order_relaxed);
		if (!whole) {
			lb_die(t, "a write with immediate taken for applied without all its segments (a check of this library "
			       "failed)");
			return;
		}
		if (head - atomic_load_explicit(&q->wimm_tail, memory_order_acquire) >= LB_RMA_WIMM) {
			lb_rma_refuse(t, q, h, RDMANY_WIRE_RNAK_INV_REQ, "more writes with immediate ahead of their records than a channel "
				      "has credits");
			return;
		}
		q->wimm[head % LB_RMA_WIMM] = (struct lb_rwimm){ .session = q->session, .len = q->req_done };
		atomic_store_explicit(&q->wimm_head, head + 1, memory_order_release);
	}
	if (q->rc) {
		/* every request a reliable queue pair applies is acknowledged, at the end of the pass that applied it (one
		 * acknowledgement covers all of them): a requester whose last request asked for none (RDMANY_WIRE_RF_ACKREQ) and
		 * that waits for an earlier one's completion is never left waiting */
		q->ack_rseq = h->rseq;
		q->ack_owed = 1;
		t->rma_pend = 1;
	}
}

/* The request number an answer's 32 bits name: the one at or below the last sent (sent) with those low bits. Exact
 * while the requests answered lie within 2^32 of the last one sent, which the verbs layer's held completions bound
 * (a queue pair's outstanding requests are at most its send queue). Never wraps, never reads 0 as "none". */
static uint64_t lb_rseq_ext(uint64_t sent, uint32_t v)
{
	uint64_t x = (sent & ~(uint64_t)0xFFFFFFFFu) | v;
	return x > sent && x >= ((uint64_t)1 << 32) ? x - ((uint64_t)1 << 32) : x;
}

/* A response's header was taken (this end is the requester). Lock held. */
static void lb_rma_rsp_begin(struct lb_ep *t, const struct rdmany_wire_rop *h)
{
	struct lb_rqp *q = lb_rqp_find(t, h->dst_qpn);

	if (!q || q->session != t->peer_session || q->peer_qpn != h->src_qpn) {
		t->st_rma_dropped++;            /* for an entry gone, or of an earlier session: dropped */
		if (q)
			lb_rqp_stale(t, q);
		return;
	}
	if (h->kind == RDMANY_WIRE_RK_ACK || h->kind == RDMANY_WIRE_RK_NAK) {
		if (h->len || (int32_t)(h->rseq - (uint32_t)q->sent_rseq) > 0 ||
		    (h->kind == RDMANY_WIRE_RK_NAK && (h->code < RDMANY_WIRE_RNAK_INV_REQ || h->code > RDMANY_WIRE_RNAK_QP_ERR))) {
			lb_die(t, "an answer to a request this end never sent");
			return;
		}
		uint64_t n = lb_rseq_ext(q->sent_rseq, h->rseq);
		if (n > q->sent_rseq) {         /* more than 2^31 behind while fewer than 2^32 were sent: never sent */
			lb_die(t, "an answer to a request this end never sent");
			return;
		}
		if (h->kind == RDMANY_WIRE_RK_ACK) {
			if (n > atomic_load_explicit(&q->acked, memory_order_relaxed))
				atomic_store_explicit(&q->acked, n, memory_order_release);
		} else if (!atomic_load_explicit(&q->nak, memory_order_relaxed)) {
			atomic_store_explicit(&q->nak_rseq, n, memory_order_relaxed);
			atomic_store_explicit(&q->nak, h->code, memory_order_release);
			atomic_fetch_add_explicit(&t->rma_events, 1, memory_order_release);
		}
		return;
	}
	if (h->kind != RDMANY_WIRE_RK_RDATA && h->kind != RDMANY_WIRE_RK_ARES) {
		lb_die(t, "an answer of an unknown kind");
		return;
	}
	struct lb_rread *r = q->rd_count ? &q->rd[q->rd_head] : NULL;
	if (h->kind == RDMANY_WIRE_RK_ARES) {
		if (!r || !r->atomic || h->rseq != (uint32_t)r->rseq || h->len != 8 || h->raddr ||
		    (h->flags & (RDMANY_WIRE_RF_FIRST | RDMANY_WIRE_RF_LAST)) != (RDMANY_WIRE_RF_FIRST | RDMANY_WIRE_RF_LAST)) {
			lb_die(t, "an atomic's answer that matches no atomic of this end");
			return;
		}
	} else if (!r || r->atomic || h->rseq != (uint32_t)r->rseq || h->raddr != r->got || h->len > r->total - r->got ||
		   ((h->flags & RDMANY_WIRE_RF_LAST) != 0) != (r->got + h->len == r->total)) {
		lb_die(t, "read data that matches no read of this end");
		return;
	}
	t->cur_qp = q;
	t->sc_rd = r;
	/* where offset `got` lies in its buffers */
	size_t off = r->got;
	t->sc_i = 0;
	while (t->sc_i < r->niov && off >= r->iov[t->sc_i].len)
		off -= r->iov[t->sc_i++].len;
	t->sc_off = off;
}

/* Activity for the progress thread (lb_helper): counted under the lock, read without it (a plain store: no
 * read-modify-write instruction per operation). */
static inline void lb_activity(struct lb_ep *t)
{
	atomic_store_explicit(&t->st_activity, atomic_load_explicit(&t->st_activity, memory_order_relaxed) + 1,
			      memory_order_relaxed);
}

#ifdef RDMANY_TESTING
/* RDMANY_TEST_STALE_OP_DST=1 (the suite's builds only): the op_dst guard taken away, and a one-sided operation's
 * payload sent down the two-sided branch (lb_rma_begin): the guard's run that must fail (os-write). */
static int lb_test_stale_op_dst(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, getenv("RDMANY_TEST_STALE_OP_DST") && atoi(getenv("RDMANY_TEST_STALE_OP_DST")),
				      memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
}

/* RDMANY_TEST_NO_OP_DST_GUARD=1 (the suite's builds only): the op_dst guard taken away whole, its clearing and its
 * check, as before 4d6bdb61, and nothing else (closed-split-full-end-no-guard-is-caught: with the first design of the
 * closed header's op, a stale destination written). */
static int lb_test_no_guard(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, getenv("RDMANY_TEST_NO_OP_DST_GUARD") && atoi(getenv("RDMANY_TEST_NO_OP_DST_GUARD")),
				      memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
}

#endif

/* A one-sided operation's 48 bytes of header are all here (t->rop_buf). Lock held. */
static void lb_rma_begin(struct lb_ep *t)
{
	struct rdmany_wire_rop h;

	memcpy(&h, t->rop_buf, sizeof(h));
	t->cur = h;
	t->op_rma = 1;
	t->op_left = h.len;
	/* A one-sided operation's payload goes to lb_rma_data, never to op_dst: a two-sided write's destination is not
	 * kept past its own end, so that nothing that clears op_rma inside a payload could make a later frame land at
	 * it (a guard: no path does so, Round 30 of the review; the transport's end of a one-sided session must not) */
	t->op_dst_set = 0;
#ifdef RDMANY_TESTING
	if (lb_test_stale_op_dst()) {
		/* (tests only: the guard taken away, and op_rma cleared at once for a payload, as an end of the session
		 * inside it would: the payload reaches the two-sided branch with the destination an earlier operation left) */
		if (h.len) {
			t->op_rma = 0;
			return;
		}
	} else if (lb_test_no_guard()) {
		/* (tests only: the guard taken away whole) */
	} else
#endif
	t->op_dst = NULL;
	t->op_pad = (16 - (h.len & 15)) & 15;
	t->cur_qp = NULL;
	t->cur_key = NULL;
	t->wr_dst = NULL;
	t->wr_body = 0;
	t->wr_tail_len = 0;
	t->wr_tail_dst = NULL;
	t->at_dst = NULL;
	t->at_have = 0;
	t->sc_rd = NULL;
	if (h.type == RDMANY_WIRE_OP_RREQ) {
		lb_activity(t);                 /* a request (an answer is not activity: B9) */
		t->rma_used = 1;
		lb_rma_req_begin(t, &h);
	} else {
		lb_rma_rsp_begin(t, &h);
	}
	if (!t->op_left && !t->dead)
		lb_rma_end(t);
}

/* ---- sending one-sided operations ---- */

/* The peer's window takes `frames` more frames now (under stage R2, its half for new frames: lb_window). */
static int lb_win_ok(const struct lb_ep *t, uint32_t frames)
{
	return lb_hwfc(t) || (uint32_t)(t->tx_fseq - t->peer_ack) + frames + LB_RESERVE <= lb_window(t);
}

/* The burst under construction, of `frames` frames, leaves at once in lb_flush, which would otherwise wait: no hello
 * is owed first, the peer's window takes it, and under stage R2 no round is under way or owed (nothing new leaves in
 * sequence before it: lb_r2_behind) and the store has room for it. Lock held. */
static int lb_flush_now_ok(struct lb_ep *t, uint32_t frames)
{
	return !t->hello_dirty && !lb_r2_behind(t) && lb_win_ok(t, frames) && lb_r2_room(t, frames, LB_RESERVE);
}

/* A burst under construction with room for a header and 64 bytes of data, without waiting: 0, -EAGAIN (not now),
 * -1 (the link is down). Lock held. */
static int lb_rop_room_now(struct lb_ep *t)
{
	for (;;) {
		if (t->dead || !t->established)
			return -1;
		if (t->burst && t->burst_cap - t->burst_len >= RDMANY_WIRE_ROP_LEN + 64)
			return 0;
		if (t->burst && t->burst_len > sizeof(struct rdmany_wire_bhdr)) {
			if (!lb_flush_now_ok(t, (uint32_t)((t->burst_len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME)))
				return -EAGAIN;
			if (lb_flush(t))
				return -1;
			continue;
		}
		if (t->burst)
			return -EAGAIN;         /* an empty burst too small for one (a link that offers little space) */
		if (!lb_win_ok(t, 2))
			return -EAGAIN;
		size_t cap = 0;
		uint8_t *b = t->lops->tx_get(t->link, &cap);
		if (!b)
			return -EAGAIN;
		size_t most = lb_burst_most(t);   /* (the peer's window, and stage R2's store) */
		t->burst = b;
		t->burst_cap = cap < most ? cap : most;
		t->burst_len = sizeof(struct rdmany_wire_bhdr);
		t->burst_owners = 0;
	}
}

/* Bytes of data the burst under construction takes after a header, from `left`: all of it, or as much as fits so
 * that the last segment keeps 16 bytes at least (its tail). */
static uint32_t lb_rop_chunk(const struct lb_ep *t, uint32_t left)
{
	size_t room = (t->burst_cap - t->burst_len - RDMANY_WIRE_ROP_LEN) & ~(size_t)15;
	if (left <= room)
		return left;
	if (left - room < 16)
		room -= 16;
	return (uint32_t)room;
}

/* Put a header and its data (gathered from iov at *cur, *curoff) in the burst under construction, which has the room
 * (lb_rop_chunk). Lock held. */
static void lb_rop_put(struct lb_ep *t, const struct rdmany_wire_rop *h, const struct rdmany_iov *iov, int *cur, size_t *curoff,
		       const uint8_t *flat, uint32_t n)
{
	uint8_t *p = t->burst + t->burst_len;
	size_t padded = ((size_t)n + 15) & ~(size_t)15;

	if (h->type == RDMANY_WIRE_OP_RREQ)
		t->burst_owners |= lb_owner_bit(rdmany_tx_owner);  /* (a write with immediate's write: stage R2's count) */
	memcpy(p, h, RDMANY_WIRE_ROP_LEN);
	p += RDMANY_WIRE_ROP_LEN;
	if (flat) {
		memcpy(p, flat, n);
	} else {
		for (uint32_t done = 0; done < n;) {
			size_t c = iov[*cur].len - *curoff < n - done ? iov[*cur].len - *curoff : n - done;
			memcpy(p + done, (const uint8_t *)iov[*cur].base + *curoff, c);
			done += (uint32_t)c;
			*curoff += c;
			if (*curoff == iov[*cur].len) {
				(*cur)++;
				*curoff = 0;
			}
		}
	}
	if (padded != n)
		memset(p + n, 0, padded - n);
	t->burst_len += RDMANY_WIRE_ROP_LEN + padded;
}

/* A request, cut over bursts: each segment carries the header with its address advanced, FIRST on the first, LAST
 * (with the acknowledgement asked and the immediate) on the last. Waits for room, as a send does. 0, or -1 (the link
 * is down). Lock held. */
static int lb_rma_send_req(struct lb_ep *t, struct rdmany_wire_rop *h, const struct rdmany_iov *iov, int niov)
{
	uint32_t total = h->kind == RDMANY_WIRE_RK_WRITE ? h->total : 0, left = total;
	unsigned keep = h->flags & (RDMANY_WIRE_RF_ACKREQ | RDMANY_WIRE_RF_IMM);
	uint64_t raddr = h->raddr;
	int cur = 0;
	size_t curoff = 0;

	(void)niov;
#ifdef RDMANY_TESTING
	/* tests only (RDMANY_TEST_RMA_SEGKEY=<key>[:<n>]): every segment of a write after its first, or only its n-th
	 * (from 1), names that key, as a peer that is not this library might send them (the responder checks each
	 * segment on its own) */
	const char *segkey = h->kind == RDMANY_WIRE_RK_WRITE ? getenv("RDMANY_TEST_RMA_SEGKEY") : NULL;
	uint32_t seg_key = 0, rkey = h->rkey;
	unsigned long seg_only = 0, seg = 1;
	if (segkey && *segkey) {
		char *end = NULL;
		seg_key = (uint32_t)strtoul(segkey, &end, 0);
		if (end && *end == ':')
			seg_only = strtoul(end + 1, NULL, 0);
	} else {
		segkey = NULL;
	}
#endif
	if (total > RDMANY_LINK_FRAME && t->lops->tx_plan)
		t->lops->tx_plan(t->link, total);
	h->flags = RDMANY_WIRE_RF_FIRST;
	do {
		if (lb_room(t, RDMANY_WIRE_ROP_LEN + 64))
			return -1;
		uint32_t n = lb_rop_chunk(t, left);
		h->len = n;
		h->raddr = raddr + (total - left);
		if (n == left)
			h->flags |= RDMANY_WIRE_RF_LAST | keep;
		lb_rop_put(t, h, iov, &cur, &curoff, NULL, n);
		h->flags &= ~RDMANY_WIRE_RF_FIRST;
#ifdef RDMANY_TESTING
		if (segkey) {
			seg++;
			h->rkey = !seg_only || seg == seg_only ? seg_key : rkey;
		}
#endif
		left -= n;
		if (t->burst_cap - t->burst_len < RDMANY_WIRE_ROP_LEN + 64 && lb_flush(t))
			return -1;
	} while (left);
	return 0;
}

/* Read data of response `r`, as far as the peer's window takes it now and *budget allows (it is lowered by what
 * leaves). 1: all of it left, 0: not now (the window, or the budget: the next pass resumes at r->off), -1: the link
 * is down. Each piece checks that the region is still the one the read was taken against. Lock held. */
static int lb_rma_serve_read(struct lb_ep *t, struct lb_rresp *r, struct lb_rqp *q, size_t *budget)
{
	struct rdmany_wire_rop h = { .type = RDMANY_WIRE_OP_RRSP, .dst_qpn = q->peer_qpn, .src_qpn = q->qpn, .rseq = r->rseq,
			    .kind = RDMANY_WIRE_RK_RDATA, .total = r->total };

	do {
		const uint8_t *src = NULL;
		if (r->total) {
			struct lb_rkey *k = lb_rkey_find(t, r->key);
			if (!k || k->gen != r->kgen) {
				struct rdmany_wire_rop req = { .type = RDMANY_WIRE_OP_RREQ, .kind = RDMANY_WIRE_RK_READ, .rseq = r->rseq, .rkey = r->key,
						      .raddr = r->raddr, .total = r->total };
				lb_rma_refuse(t, q, &req, RDMANY_WIRE_RNAK_ACCESS, "the region went away while it was read");
				return 1;
			}
			uint64_t at = r->raddr - k->k.iova + r->off;
			if (r->raddr < k->k.iova || at > k->k.len || r->total - r->off > k->k.len - at) {
				lb_die(t, "a one-sided read outside its region was stopped (a check of this library failed)");
				return -1;
			}
			src = k->k.va + at;
		}
		if (!*budget)
			return 0;               /* this pass has sent its share: the lock goes back to the others */
		size_t amd_room = SIZE_MAX;
		if (t->link->caps & RDMANY_LINK_CAP_NO_SEND_FIRST) {
			/* at most LB_AMD_INFLIGHT frames waiting in this end's transmit path, the burst under construction
			 * and this piece counted (read straight from the link: lb_tx_reading's statistics are the quiet
			 * rule's). A piece that does not fit the burst under construction starts a new one (lb_rop_room_now
			 * sends the full one first): the new burst's first frame, which holds its header, is counted too;
			 * without it the cap was 33 */
			uint64_t left;
			uint32_t pending, held;
			if (t->lops->tx_state && !t->lops->tx_state(t->link, &left, &pending)) {
				held = pending + (uint32_t)(t->burst ? (t->burst_len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME : 0);
				if (!t->burst || t->burst_cap - t->burst_len < RDMANY_WIRE_ROP_LEN + 64)
					held++;
				if (held >= LB_AMD_INFLIGHT)
					return 0;
				amd_room = (size_t)(LB_AMD_INFLIGHT - held) * RDMANY_LINK_FRAME;
				if (amd_room < RDMANY_WIRE_ROP_LEN + 64)
					return 0;
			}
		}
		unsigned sessions = t->rma_sessions;
		int rc = lb_rop_room_now(t);
		if (rc)
			return rc == -EAGAIN ? 0 : -1;
		if (sessions != t->rma_sessions)
			return -1;              /* the peer's session ended while room was made: the read went with it */
		uint32_t n = lb_rop_chunk(t, r->total - r->off);
		/* a piece is only ever cut, never grown: past what remains it would take bytes beyond the region */
		if (n > *budget) {
			if (*budget < 16)
				return 0;       /* the pass ends here; the next one resumes at r->off */
			n = (uint32_t)(*budget & ~(size_t)15);  /* the last piece of the pass */
		}
		if (n > amd_room - RDMANY_WIRE_ROP_LEN)
			n = (uint32_t)((amd_room - RDMANY_WIRE_ROP_LEN) & ~(size_t)15);      /* within the AMD position's cap */
		if (n > r->total - r->off) {
			lb_die(t, "a piece of read data beyond its read was stopped (a check of this library failed)");
			return -1;
		}
		h.len = n;
		h.raddr = r->off;
		h.flags = (r->off == 0 ? RDMANY_WIRE_RF_FIRST : 0) | (r->off + n == r->total ? RDMANY_WIRE_RF_LAST : 0);
		lb_rop_put(t, &h, NULL, NULL, NULL, src ? src : (const uint8_t *)"", n);
		r->off += n;
		t->st_rma_served += n;
		*budget = *budget > n ? *budget - n : 0;
	} while (r->off < r->total);
	return 1;
}

/* Whether answer `r` (read data, an atomic's result) of queue pair `q` leaves: always while the queue pair has refused
 * nothing; once it refused a request of its peer, only for a request taken before that one, as InfiniBand's responders
 * answer in order (the refusal's NAK, queued after them, then says that every request before it was applied, and the
 * requester takes their data first); never once its queue pair is in the error state (RDMANY_WIRE_RNAK_QP_ERR: its application's
 * word, or its peer's session ended). Without this, a read or an atomic taken before a refusal of the same queue pair
 * completed at the requester as a success without its data (N1). Lock held. */
static int lb_rma_answers(const struct lb_ep *t, const struct lb_rqp *q, const struct lb_rresp *r)
{
	int refused = atomic_load_explicit(&q->refused, memory_order_relaxed);

	(void)t;                                /* (read by the tests' switch only) */
	return !refused || (refused != RDMANY_WIRE_RNAK_QP_ERR && (int32_t)(r->rseq - q->refused_rseq) < 0 && !LB_DROP_ANSWERS(t));
}

/* What this end owes its peer's queue pairs: acknowledgements, then refusals and read data in the order owed (an
 * acknowledgement covers requests applied, never one refused, and a read completes by its data). Lock held, not inside
 * a receive or a burst's construction by this thread. */
static void lb_rma_serve(struct lb_ep *t)
{
	unsigned sessions = t->rma_sessions;
	uint64_t put = t->st_rma_resp + t->st_rma_served, served = t->st_rma_served;
	size_t budget = LB_RMA_SERVE_BUDGET;

	if (!t->rma_pend && !t->resp_n)
		return;                         /* nothing owed: every progress call comes here */
#ifdef RDMANY_TESTING
	/* tests only (RDMANY_TEST_RMA_SERVE_UNBOUNDED=1): no budget, as before it, so that os-read-budget must fail */
	static _Atomic int unbounded = -1;
	if (atomic_load_explicit(&unbounded, memory_order_relaxed) < 0) {
		const char *v = getenv("RDMANY_TEST_RMA_SERVE_UNBOUNDED");
		atomic_store_explicit(&unbounded, v && *v && atoi(v) ? 1 : 0, memory_order_relaxed);
	}
	if (atomic_load_explicit(&unbounded, memory_order_relaxed))
		budget = SIZE_MAX;
#endif
	if (t->rma_serving || !t->established || t->dead || t->raw_tx || t->quiet)
		return;
	t->rma_serving = 1;
	LB_RQP_EACH(t, q) {
		if (!q->ack_owed)
			continue;
		if (atomic_load_explicit(&q->refused, memory_order_relaxed)) {
			q->ack_owed = 0;
			continue;
		}
		struct rdmany_wire_rop h = { .type = RDMANY_WIRE_OP_RRSP, .dst_qpn = q->peer_qpn, .src_qpn = q->qpn, .rseq = q->ack_rseq,
				    .kind = RDMANY_WIRE_RK_ACK, .flags = RDMANY_WIRE_RF_FIRST | RDMANY_WIRE_RF_LAST };
		if (lb_rop_room_now(t) || sessions != t->rma_sessions)
			goto out;
		lb_rop_put(t, &h, NULL, NULL, NULL, (const uint8_t *)"", 0);
		q->ack_owed = 0;
		t->st_rma_resp++;
	}
	while (t->resp_n) {
		struct lb_rresp *r = &t->resp[t->resp_head];
		struct lb_rqp *q = lb_rqp_find(t, r->qpn);
		int rc = 1;
		if (q && r->kind == RDMANY_WIRE_RK_NAK) {
			struct rdmany_wire_rop h = { .type = RDMANY_WIRE_OP_RRSP, .dst_qpn = q->peer_qpn, .src_qpn = q->qpn, .rseq = r->rseq,
					    .kind = RDMANY_WIRE_RK_NAK, .code = r->code, .flags = RDMANY_WIRE_RF_FIRST | RDMANY_WIRE_RF_LAST };
			rc = lb_rop_room_now(t);
			if (!rc && sessions != t->rma_sessions)
				rc = -1;
			if (!rc) {
				lb_rop_put(t, &h, NULL, NULL, NULL, (const uint8_t *)"", 0);
				rc = 1;
			} else {
				rc = rc == -EAGAIN ? 0 : -1;
			}
		} else if (q && r->kind == RDMANY_WIRE_RK_ARES && lb_rma_answers(t, q, r)) {
			struct rdmany_wire_rop h = { .type = RDMANY_WIRE_OP_RRSP, .dst_qpn = q->peer_qpn, .src_qpn = q->qpn, .rseq = r->rseq,
					    .kind = RDMANY_WIRE_RK_ARES, .len = 8, .total = 8, .flags = RDMANY_WIRE_RF_FIRST | RDMANY_WIRE_RF_LAST };
			rc = lb_rop_room_now(t);
			if (!rc && sessions != t->rma_sessions)
				rc = -1;
			if (!rc) {
				uint8_t v[8];
				memcpy(v, &r->val, 8);
				lb_rop_put(t, &h, NULL, NULL, NULL, v, 8);
				t->st_rma_served += 8;
				rc = 1;
				if (q->reads_in)
					q->reads_in--;
			} else {
				rc = rc == -EAGAIN ? 0 : -1;
			}
		} else if (q && r->kind == RDMANY_WIRE_RK_RDATA && lb_rma_answers(t, q, r)) {
#ifdef RDMANY_TESTING
			if (LB_DELAY_READS_NS(t) && now_ns() - r->at_ns < LB_DELAY_READS_NS(t))
				break;          /* tests only: not yet (the next pass looks again) */
#endif
			rc = lb_rma_serve_read(t, r, q, &budget);
			if (rc > 0 && q->reads_in)
				q->reads_in--;
		}
		/* (a wait for room applies what arrives: the peer's session may have ended meanwhile, and the queue with it) */
		if (rc <= 0 || sessions != t->rma_sessions || !t->resp_n)
			break;
		t->st_rma_resp++;
		t->resp_head = (t->resp_head + 1) % t->resp_cap;
		t->resp_n--;
	}
out:
	served = t->st_rma_served - served;     /* read data and atomic results this pass sent */
	if (served > atomic_load_explicit(&lb_g_pass_max, memory_order_relaxed))
		atomic_store_explicit(&lb_g_pass_max, served, memory_order_relaxed);
	/* What was put leaves now: the requester waits for it. Only then: a burst under construction that holds none of
	 * it (a credit stored before the send that follows, JACCL's order) is not flushed early. */
	put = t->st_rma_resp + t->st_rma_served != put;
	if (put && t->burst && t->burst_len > sizeof(struct rdmany_wire_bhdr) &&
	    lb_flush_now_ok(t, (uint32_t)((t->burst_len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME)))
		lb_flush(t);
	if (!put || !t->burst)
		lb_rma_tell(t);
	t->rma_pend = 0;
	LB_RQP_EACH(t, q)
		if ((t->rma_pend = q->ack_owed || q->hook_owed))
			break;
	t->rma_serving = 0;
}

/* Whether the progress thread has a reason to poll fast: a peer that has used one-sided operations in this session may
 * reach memory of this end, or answers are owed. Until the peer's first request the helper's ordinary pass (or the
 * application's own calls) serves it: a peer that never sends one (JACCL, whose memory and queue pairs carry the
 * remote access flags all the same) costs no polling thread. */
static int lb_rma_armed(const struct lb_ep *t)
{
	if (!t->rma_on)
		return 0;
	return (t->rk_n && t->rma_used && atomic_load_explicit(&t->rma_armed_qps, memory_order_relaxed)) || t->resp_n;
}

/* ---- the operations of struct rdmany_rma_ops ---- */

static int lb_rma_key_add(struct rdmany_link_ep *ep, const struct rdmany_rma_key *k)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	struct lb_rkey *e = calloc(1, sizeof(*e));
	int rc = 0;

	if (!e)
		return -ENOMEM;
	e->k = *k;
	if (lb_lock(t)) {
		free(e);
		return -EBUSY;
	}
	if (lb_rkey_find(t, k->key)) {
		rc = -EEXIST;
	} else if ((t->rk_n + 1) * 2 > t->rk_cap) {
		unsigned cap = t->rk_cap ? t->rk_cap * 2 : 64;
		struct lb_rkey **tab = calloc(cap, sizeof(*tab));
		if (!tab) {
			rc = -ENOMEM;
		} else {
			for (unsigned i = 0; i < t->rk_cap; i++)
				if (t->rk_tab[i])
					lb_rkey_place(tab, cap, t->rk_tab[i]);
			free(t->rk_tab);
			t->rk_tab = tab;
			t->rk_cap = cap;
		}
	}
	if (!rc) {
		e->gen = ++t->rk_gen;
		lb_rkey_place(t->rk_tab, t->rk_cap, e);
		t->rk_n++;
	}
	lb_unlock(t);
	if (rc)
		free(e);
	return rc;
}

/* Nothing lands in the region once this returns: a write under way into it is cut, and refused (its requester learns
 * it); a read of it still to be sent is refused when its turn comes. -EBUSY when this very thread is inside this back
 * end (a signal handler that interrupted it): the removal would not wait for the copy it interrupted. */
static int lb_rma_key_del(struct rdmany_link_ep *ep, uint32_t key)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	struct lb_rkey *k = NULL;

	if (lb_lock(t))
		return -EBUSY;
	if (t->rk_tab)
		for (unsigned i = lb_rk_hash(key, t->rk_cap); t->rk_tab[i]; i = (i + 1) & (t->rk_cap - 1))
			if (t->rk_tab[i]->k.key == key) {
				k = t->rk_tab[i];
				lb_rkey_unlink(t, i);
				break;
			}
	if (k && t->cur_key == k)
		lb_rma_cut(t);
	lb_unlock(t);
	free(k);
	return 0;
}

/* A new entry for queue pair `qpn`, at the number's low 16 bits, live and with room for its answers: 0; -EEXIST
 * another live queue pair of this link has the same low 16 bits; -ENOMEM. Its fields are the caller's to set, the
 * number last. Lock held. */
static int lb_rqp_new(struct lb_ep *t, uint32_t qpn, struct lb_rqp **out)
{
	unsigned hi = (qpn >> 8) & 0xFF;
	struct lb_rqp_page *pg = atomic_load_explicit(&t->rq_pages[hi], memory_order_relaxed);

	if (!pg) {
		int pin;
		pg = lb_pages_onfault(t, lb_page_round(sizeof(*pg)), &pin);
		if (!pg)
			return -ENOMEM;
		pg->pin = pin;
		atomic_store_explicit(&t->rq_pages[hi], pg, memory_order_release);
	}
	struct lb_rqp *q = &pg->e[qpn & 0xFF];
	if (atomic_load_explicit(&q->qpn, memory_order_relaxed))
		return -EEXIST;
	/* the answers' ring: LB_RMA_RESP_QP for every live entry, this one included */
	unsigned need = (t->rq_n + 1) * LB_RMA_RESP_QP;
	if (need > t->resp_cap) {
		unsigned cap = t->resp_cap ? t->resp_cap : 16 * LB_RMA_RESP_QP;
		while (cap < need)
			cap *= 2;
		int pin;
		struct lb_rresp *r = lb_pages(t, lb_page_round(cap * sizeof(*r)), &pin);
		if (!r)
			return -ENOMEM;
		for (unsigned i = 0; i < t->resp_n; i++)
			r[i] = t->resp[(t->resp_head + i) % t->resp_cap];
		if (t->resp) {
			lb_unpin(t->resp, lb_page_round(t->resp_cap * sizeof(*t->resp)), t->resp_pin);
			munmap(t->resp, lb_page_round(t->resp_cap * sizeof(*t->resp)));
		}
		t->resp = r;
		t->resp_cap = cap;
		t->resp_head = 0;
		t->resp_pin = pin;
	}
	q->live_prev = NULL;
	q->live_next = t->rq_live;
	if (t->rq_live)
		t->rq_live->live_prev = q;
	t->rq_live = q;
	t->rq_n++;
	*out = q;
	return 0;
}

static int lb_rma_qp_set(struct rdmany_link_ep *ep, const struct rdmany_rma_qp *s)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	struct lb_rqp *q;

	if (!s->qpn)
		return -EINVAL;
	if (lb_lock(t))
		return -EBUSY;
	q = lb_rqp_find(t, s->qpn);
	if (!q) {
		int rc = lb_rqp_new(t, s->qpn, &q);
		if (rc) {
			lb_unlock(t);
			return rc;
		}
		/* a new entry: everything but the number first, the number last (readers without the lock look it up) */
		/* the session it serves: the one established, unless that process's header reads closed already (its
		 * session is over, though no goodbye came: lb_rma_peer_closed), or none: the next one, adopted at its
		 * establishment (lb_rma_session_start) */
		q->session = t->established && !t->rma_left ? t->peer_session : 0;
		atomic_store_explicit(&q->refused, 0, memory_order_relaxed);
		q->next_rseq = LB_RSEQ_START(t);        /* 1 (the suite may start elsewhere: RDMANY_TEST_RSEQ_START) */
		q->in_req = 0;
		q->ack_owed = 0;
		q->reads_in = 0;
		q->uc_refused = 0;
		q->said = 0;
		q->hook_owed = 0;
		/* its writes with immediate: none (no channel takes from an entry before its number is stored, below) */
		atomic_store_explicit(&q->wimm_head, 0, memory_order_relaxed);
		atomic_store_explicit(&q->wimm_tail, 0, memory_order_relaxed);
		atomic_store_explicit(&q->wimm_floor, 0, memory_order_relaxed);
		q->sent_rseq = 0;
		atomic_store_explicit(&q->acked, 0, memory_order_relaxed);
		atomic_store_explicit(&q->done, 0, memory_order_relaxed);
		atomic_store_explicit(&q->nak_rseq, 0, memory_order_relaxed);
		atomic_store_explicit(&q->nak, 0, memory_order_relaxed);
		q->rd_head = 0;
		q->rd_count = 0;
	}
	q->peer_qpn = s->peer_qpn;
	q->pd = s->pd;
	q->access = s->access;
	q->max_dest_rd = s->max_dest_rd;
	q->rc = s->rc;
	q->state = s->state;
	atomic_store_explicit(&q->qpn, s->qpn, memory_order_release);
	lb_rma_count(t);
	lb_unlock(t);
	return 0;
}

static void lb_rma_qp_del(struct rdmany_link_ep *ep, uint32_t qpn)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	struct lb_rqp *q;
	int held = lb_lock(t) == 0;

	q = lb_rqp_find(t, qpn);
	if (q) {
		if (t->cur_qp == q) {
			/* the operation under way for it: its data is dropped */
			t->cur_qp = NULL;
			t->cur_key = NULL;
			t->wr_dst = NULL;
			t->wr_tail_dst = NULL;
			t->sc_rd = NULL;
		}
		t->at_dst = NULL;
		/* what it owed its peer goes */
		unsigned n = 0;
		for (unsigned i = 0; i < t->resp_n; i++) {
			struct lb_rresp *r = &t->resp[(t->resp_head + i) % t->resp_cap];
			if (r->qpn != qpn)
				t->resp[(t->resp_head + n++) % t->resp_cap] = *r;
		}
		t->resp_n = n;
		q->ack_owed = 0;
		q->hook_owed = 0;
		lb_wimm_clear(q);       /* the writes with immediate it applied complete nothing of a later entry */
		/* out of the live entries; its slot is free again once the number is 0 */
		if (q->live_prev)
			q->live_prev->live_next = q->live_next;
		else
			t->rq_live = q->live_next;
		if (q->live_next)
			q->live_next->live_prev = q->live_prev;
		q->live_next = q->live_prev = NULL;
		t->rq_n--;
		atomic_store_explicit(&q->qpn, 0, memory_order_release);
		lb_rma_count(t);
	}
	if (held)
		lb_unlock(t);
}

static int lb_rma_post(struct rdmany_link_ep *ep, uint32_t qpn, uint32_t peer_qpn, const struct rdmany_rma_req *r)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	struct lb_rqp *q;
	int rc = 0;

	if (lb_lock(t))
		return -EAGAIN;
	q = lb_rqp_find(t, qpn);
	if (t->dead)
		rc = -EPIPE;
	else if (!t->established)
		rc = -EAGAIN;
	else if (!t->rma_on || !(t->peer_features & RDMANY_WIRE_F_RMA))
		rc = -EOPNOTSUPP;
	else if ((r->kind == RDMANY_RMA_FADD || r->kind == RDMANY_RMA_CSWAP) && (!t->atomic_on || !(t->peer_features & RDMANY_WIRE_F_ATOMIC)))
		rc = -EOPNOTSUPP;
	else if (!q || atomic_load_explicit(&q->refused, memory_order_relaxed))
		rc = -EPIPE;
	else if ((r->kind == RDMANY_RMA_FADD || r->kind == RDMANY_RMA_CSWAP) && (r->niov != 1 || r->iov[0].len != 8))
		rc = -EINVAL;
	else if ((r->kind == RDMANY_RMA_READ || r->kind == RDMANY_RMA_FADD || r->kind == RDMANY_RMA_CSWAP) &&
		 (q->rd_count == LB_RMA_RD || r->niov > RDMANY_MAX_IOV))
		rc = -EAGAIN;
	if (rc) {
		lb_unlock(t);
		return rc;
	}
	if (!t->test_src_read) {
		/* tests only: RDMANY_TEST_RMA_SRC=<qpn>:<claimed>, the requests of queue pair qpn claim another source,
		 * as a peer that is not this library might (read at the first request) */
		const char *v = getenv("RDMANY_TEST_RMA_SRC");
		unsigned a, b;
		if (v && sscanf(v, "%u:%u", &a, &b) == 2) {
			t->test_src_from = a;
			t->test_src = b;
		}
		t->test_src_read = 1;
	}
	struct rdmany_wire_rop h = { .type = RDMANY_WIRE_OP_RREQ, .dst_qpn = peer_qpn, .src_qpn = t->test_src && qpn == t->test_src_from ? t->test_src : qpn,
			    .rseq = (uint32_t)r->rseq, .rkey = r->rkey, .raddr = r->raddr, .total = r->total };
	/* (the wire carries the request number's low 32 bits; imm and mseq stay 0, reserved) */
	h.flags = ((r->flags & RDMANY_RMA_ACKREQ) ? RDMANY_WIRE_RF_ACKREQ : 0) |
		  ((r->flags & RDMANY_RMA_IMM) && r->kind == RDMANY_RMA_WRITE ? RDMANY_WIRE_RF_IMM : 0);
	int atomic = r->kind == RDMANY_RMA_FADD || r->kind == RDMANY_RMA_CSWAP;
	h.kind = r->kind == RDMANY_RMA_WRITE ? RDMANY_WIRE_RK_WRITE : r->kind == RDMANY_RMA_READ ? RDMANY_WIRE_RK_READ : r->kind == RDMANY_RMA_FADD ?
		 RDMANY_WIRE_RK_FADD : RDMANY_WIRE_RK_CSWAP;
	if (r->kind == RDMANY_RMA_READ || atomic) {
		/* where its data goes, before the request can be answered */
		struct lb_rread *d = &q->rd[(q->rd_head + q->rd_count) % LB_RMA_RD];
		d->rseq = r->rseq;
		d->total = atomic ? 8 : r->total;
		d->got = 0;
		d->lost = 0;
		d->atomic = atomic;
		d->niov = r->niov;
		memcpy(d->iov, r->iov, sizeof(*r->iov) * (size_t)r->niov);
		for (int i = 0; i < r->niov; i++)
			d->lkeys[i] = r->lkeys ? r->lkeys[i] : 0;
		q->rd_count++;
	}
	q->sent_rseq = r->rseq;
	if (atomic) {
		/* one segment: the header and its 16 bytes of operands */
		uint8_t ops[RDMANY_WIRE_ATOMIC_OPS];
		uint64_t b = r->kind == RDMANY_RMA_CSWAP ? r->swap : 0;
		memcpy(ops, &r->compare_add, 8);
		memcpy(ops + 8, &b, 8);
		h.total = 8;
		h.len = RDMANY_WIRE_ATOMIC_OPS;
		h.flags |= RDMANY_WIRE_RF_FIRST | RDMANY_WIRE_RF_LAST;
		rc = 0;
		if (lb_room(t, RDMANY_WIRE_ROP_LEN + 64))
			rc = -EPIPE;
		else
			lb_rop_put(t, &h, NULL, NULL, NULL, ops, RDMANY_WIRE_ATOMIC_OPS);
		if (!rc && t->burst_cap - t->burst_len < RDMANY_WIRE_ROP_LEN + 64 && lb_flush(t))
			rc = -EPIPE;
	} else {
		rc = lb_rma_send_req(t, &h, r->iov, r->niov) ? -EPIPE : 0;
	}
	lb_unlock(t);
	return rc;
}

static void lb_rma_state(struct rdmany_link_ep *ep, uint32_t qpn, struct rdmany_rma_state *st)
{
	struct lb_rqp *q = lb_rqp_find((struct lb_ep *)ep, qpn);

	memset(st, 0, sizeof(*st));
	if (!q)
		return;
	st->nak = atomic_load_explicit(&q->nak, memory_order_acquire);
	st->nak_rseq = atomic_load_explicit(&q->nak_rseq, memory_order_relaxed);
	st->acked = atomic_load_explicit(&q->acked, memory_order_acquire);
	st->done = atomic_load_explicit(&q->done, memory_order_acquire);
	st->refused = atomic_load_explicit(&q->refused, memory_order_acquire);
}

/* The oldest write with immediate queue pair `qpn` applied, for its channel's record (section "One-sided operations",
 * "The record of a write with immediate"). The channel's thread only (the queue pair's lock), without the back end's
 * lock: it alone moves wimm_tail. Fails closed: an entry of another session than the channel's is taken and refused,
 * never matched, and a session of 0 (a channel that read none) matches no entry, every entry having been applied under
 * an established session. */
static int lb_rma_wimm_pop(struct rdmany_link_ep *ep, uint32_t qpn, uint64_t session, uint32_t *len)
{
	struct lb_rqp *q = lb_rqp_find((struct lb_ep *)ep, qpn);

	if (!q || atomic_load_explicit(&q->refused, memory_order_acquire))
		return -1;
	uint32_t tail = atomic_load_explicit(&q->wimm_tail, memory_order_relaxed);
	uint32_t floor = atomic_load_explicit(&q->wimm_floor, memory_order_acquire);
	if ((int32_t)(floor - tail) > 0)
		tail = floor;                   /* cleared since: none of those is taken */
	if (tail == atomic_load_explicit(&q->wimm_head, memory_order_acquire)) {
		atomic_store_explicit(&q->wimm_tail, tail, memory_order_release);
		return 0;
	}
	struct lb_rwimm e = q->wimm[tail % LB_RMA_WIMM];
	atomic_store_explicit(&q->wimm_tail, tail + 1, memory_order_release);
	if (!session || e.session != session)
		return -2;
	*len = e.len;
	return 1;
}

/* The peer session this back end serves now, or 0: what a channel reads once, when it comes up. The hello that set it
 * was taken before anything of that session was applied (lb_rx_hello), the peer's slot that brings the channel up
 * among it: the channel's acquire load of that slot orders this load after the store. */
static uint64_t lb_rma_session(struct rdmany_link_ep *ep)
{
	return __atomic_load_n(&((struct lb_ep *)ep)->peer_session, __ATOMIC_ACQUIRE);
}

static int lb_rma_peer(struct rdmany_link_ep *ep)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int r;

	if (lb_lock(t))
		return -1;
	r = !t->established ? -1 : (t->peer_features & RDMANY_WIRE_F_RMA) != 0;
	lb_unlock(t);
	return r;
}

/* The region of key lkey goes away: reads and atomics whose destination names it drop their data, and fail
 * (IBV_WC_LOC_PROT_ERR). By key, not by memory: a read whose destination names another region over the same memory
 * goes on (N7, os-prot-read-dereg-alias). */
static void lb_rma_forget(struct rdmany_link_ep *ep, uint32_t lkey)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int held = lb_lock(t) == 0;

	LB_RQP_EACH(t, q) {
		for (unsigned j = 0; j < q->rd_count; j++) {
			struct lb_rread *r = &q->rd[(q->rd_head + j) % LB_RMA_RD];
			if (rdmany_keys_name(r->lkeys, r->niov, lkey))
				r->lost = 1;
		}
	}
	if (held)
		lb_unlock(t);
}

static unsigned lb_rma_events(struct rdmany_link_ep *ep)
{
	return atomic_load_explicit(&((struct lb_ep *)ep)->rma_events, memory_order_acquire);
}

static const struct rdmany_rma_ops lb_rma_ops = {
	.key_add = lb_rma_key_add, .key_del = lb_rma_key_del, .qp_set = lb_rma_qp_set, .qp_del = lb_rma_qp_del,
	.post = lb_rma_post, .state = lb_rma_state, .wimm_pop = lb_rma_wimm_pop, .session = lb_rma_session,
	.peer_rma = lb_rma_peer, .forget = lb_rma_forget, .events = lb_rma_events, .peer_closed = lb_rma_peer_closed,
};

/* A datagram or a GID announcement received whole (the engine's design notes, section 24): handed to the verbs layer's
 * hook, under this lock. One of a wrong length is dropped and counted: the stream itself is intact. Lock held. */
static void lb_dgram_in(struct lb_ep *t, unsigned kind, const uint8_t *p, uint32_t len)
{
	if (!t->dgram_on) {
		/* this end's hello said it takes none (RDMANY_UD=0): the peer ignored it. Never handed on (the protection
		 * review's L9), counted, said once per link */
		if (!t->st_dg_off++)
			fprintf(stderr, "rdmany: tb %s port %u: a datagram arrived although this end takes none (RDMANY_UD=0, "
				"hello bit 4096 not offered): dropped, as every later one on this link; said once\n",
				t->link->spec, t->link->port);
		return;
	}
	if (kind == RDMANY_WIRE_OP_DGRAM) {
		void (*hook)(struct rdmany_link_ep *, const struct rdmany_dgram *, const uint8_t *, uint32_t) =
			rdmany_dgram_rx_hook;
		struct rdmany_dgram h;

		if (len < RDMANY_WIRE_DGRAM_HDR || len > RDMANY_WIRE_DGRAM_HDR + RDMANY_WIRE_DGRAM_MAX) {
			if (!t->st_dg_bad++)
				TBDBG(t, "a datagram of %u bytes, header included, dropped (a datagram is 64 to %u)", len,
				      RDMANY_WIRE_DGRAM_HDR + RDMANY_WIRE_DGRAM_MAX);
			return;
		}
		memcpy(&h, p, sizeof(h));
		h.hops = t->rx_hops;
		t->st_dg_rx++;
		if (hook)
			hook(&t->ep, &h, p + RDMANY_WIRE_DGRAM_HDR, len - RDMANY_WIRE_DGRAM_HDR);
		return;
	}
	void (*ann)(struct rdmany_link_ep *, unsigned int, const uint8_t (*)[16], unsigned int) = rdmany_gidann_rx_hook;
	struct rdmany_wire_gidann a;

	if (len < sizeof(a) || (memcpy(&a, p, sizeof(a)), a.count > RDMANY_WIRE_GIDANN_MAX) || len < sizeof(a) + 16u * a.count) {
		if (!t->st_dg_bad++)
			TBDBG(t, "a GID announcement of %u bytes, malformed, dropped", len);
		return;
	}
	t->st_gidann++;
	if (ann)
		ann(&t->ep, a.node, (const uint8_t (*)[16])(const void *)(p + sizeof(a)), a.count);
}

static void lb_rx_hello(struct lb_ep *t, const struct rdmany_wire_bhdr *h, const uint8_t *d, uint32_t len)
{
	struct rdmany_wire_hello m;

	if (h->len != RDMANY_WIRE_HELLO_LEN || len < RDMANY_WIRE_HELLO_LEN) {
		if (t->established)
			lb_die(t, "a malformed hello");
		return;
	}
	memcpy(&m, d + sizeof(*h), sizeof(m));
	if (!m.session)
		return;
	if (t->quiet) {
		/* the peer's next process (or the one taken for lost, going on) speaks first: this end answers */
		t->quiet = 0;
		TBDBG(t, "a hello heard after the peer's departure: this end answers it");
	}
	if (m.session != t->peer_session) {
		/* first sight of a peer, or the peer restarted: its memory is new */
		TBDBG(t, "hello of session %016llx (known %016llx): port %u, area 2^%u, window %u frames",
		      (unsigned long long)m.session, (unsigned long long)t->peer_session, m.port, m.area_log2, m.rx_window);
		lb_peer_lost(t, "the peer started a new session: its earlier process ended without a word, or it took this "
			     "end for lost after a silence");
		lb_peer_reset(t);
		lb_void_header(t);              /* before anything of the new session can land (see there) */
		lb_clear_area(t);               /* and nothing of the earlier process's is left for it */
		__atomic_store_n(&t->peer_session, m.session, __ATOMIC_RELEASE);
		t->rx_expect = h->fseq;
		t->peer_ack = t->tx_fseq;
		t->hello_dirty = 1;             /* it must learn that this end knows it */
	} else if (t->established) {
		if (h->fseq != t->rx_expect) {
			lb_die(t, "frames lost (hello out of sequence)");
			return;
		}
	} else {
		t->rx_expect = h->fseq;         /* until both ends know each other, frames may be lost */
	}
	t->rx_expect++;
	if (!t->established)
		t->ack_sent = t->rx_expect;
	if (m.area_log2 != t->peer_area_log2) {
		t->peer_area_log2 = m.area_log2;
		t->events++;
	}
	t->peer_window = t->force_window ? t->force_window : m.rx_window;
	t->peer_features = m.features;
	if (m.echo == t->session) {
		if (!t->established) {
			if (m.rx_window < 4 * LB_RESERVE) {
				lb_die(t, "the peer's receive window is too small");
				return;
			}
			t->established = 1;
			t->lost_told = 0;       /* a death of this session is told anew */
			t->was_up = 1;
			t->peer_ack = h->ack;
			t->events++;
			lb_rma_session_start(t);        /* queue pair entries made while no peer was known serve this one */
			/* once per peer process: what it said of its receive ring, for the link's kernel */
			if (t->lops->peer_keeps_rx)
				t->lops->peer_keeps_rx(t->link, (m.features & RDMANY_WIRE_F_KEEPS_RX) != 0);
			TBDBG(t, "peer port %u known and knowing this end: link established (its window %u frames, area 2^%u, "
			      "features 0x%x%s)", m.port, m.rx_window, m.area_log2, m.features,
			      lb_hwfc(t) ? ": its link holds frames back itself, no window toward it" : "");
			lb_r2_settled(t);
			if (lb_r2_on(t) && !lb_r2_check(t) && !t->r2.nocheck_said) {
				t->r2.nocheck_said = 1;
				fprintf(stderr, "rdmany: tb %s: stage R2 without its unit check toward this peer (both ends set "
					"RDMANY_LINK_R2_NOCHECK=1): for benchmarks only\n", t->link->spec);
			}
		} else if ((int32_t)(h->ack - t->peer_ack) > 0) {
			t->peer_ack = h->ack;
		}
	} else {
		t->hello_dirty = 1;
	}
}

/* Is the frame a hello of a session other than the peer's known one? */
static int lb_other_hello(const struct lb_ep *t, const uint8_t *d, uint32_t len)
{
	struct rdmany_wire_bhdr h;
	struct rdmany_wire_hello m;

	if (len != RDMANY_WIRE_HELLO_LEN)
		return 0;
	memcpy(&h, d, sizeof(h));
	if (h.magic != RDMANY_WIRE_MAGIC || h.kind != TBK_HELLO || h.len != RDMANY_WIRE_HELLO_LEN)
		return 0;
	memcpy(&m, d + sizeof(h), sizeof(m));
	return m.session && m.session != t->peer_session;
}

#ifdef RDMANY_TESTING
/* RDMANY_TEST_CLOSED_IN_PAYLOAD=1 (the suite's builds only; closed-split): once, at the start of a frame that
 * continues a one-sided payload, when the peer's header reads closed, the refusal of lb_rma_peer_closed is run there,
 * as a transport's look on another thread would run it on a link that drops its lock between two frames. Lock held. */
static void lb_test_closed_in_payload(struct lb_ep *t)
{
	static _Atomic int on = -1;

	if (atomic_load_explicit(&on, memory_order_relaxed) < 0)
		atomic_store_explicit(&on, lb_test_closed("RDMANY_TEST_CLOSED_IN_PAYLOAD") != 0, memory_order_relaxed);
	if (!atomic_load_explicit(&on, memory_order_relaxed) || t->test_in_payload_done || !t->op_rma || !t->op_left ||
	    t->rop_have || !t->established || !lb_header_closed(t))
		return;
	t->test_in_payload_done = 1;
	TBDBG(t, "tests: the peer's header reads closed between two frames of a one-sided payload (%llu bytes left): "
	      "its entries refused there", (unsigned long long)t->op_left);
	lb_rma_closed_refuse(t);
}
#endif

static void lb_frame(struct lb_ep *t, const uint8_t *d, uint32_t len)
{
	const uint8_t *cur = d;
	uint32_t avail = len;

	t->st_rx_frames++;
#ifdef RDMANY_TESTING
	lb_test_closed_in_payload(t);
#endif
	if (t->raw_left && len != (t->raw_left > RDMANY_LINK_FRAME ? RDMANY_LINK_FRAME : (uint32_t)t->raw_left) && lb_other_hello(t, d, len)) {
		/* A hello of another session where a raw frame was due: the peer cut its raw store short and starts
		 * over, because it took this end for lost after a silence (lb_silence: this end was stopped, or its
		 * frames did not leave) or because another process took its place. The store is lost either way;
		 * the hello is taken as such. Only when its length is not the one the raw frame must have: a raw
		 * frame is application data, and one of exactly a hello's length may read as a hello of any session
		 * (raw-hello-lookalike). Such a frame is taken as data; a real hello in that place repeats 20 ms
		 * later and is unambiguous then. */
		TBDBG(t, "a hello of a new session in the middle of a raw store: the peer started over");
		t->raw_left = 0;
		t->raw_dst = NULL;
		if (t->lops->rx_place)
			t->lops->rx_place(t->link, NULL, 0);
	}
	if (t->raw_left) {
		/* a raw frame: data of the operation that ended the last burst */
		if (len != (t->raw_left > RDMANY_LINK_FRAME ? RDMANY_LINK_FRAME : (uint32_t)t->raw_left)) {
			lb_die(t, "a raw frame of unexpected length (frames lost?)");
			return;
		}
		if (t->raw_dst) {
			if (d == t->raw_dst) {
				t->st_raw_rx_direct += len;     /* the link received it in place */
			} else {
				memcpy(t->raw_dst, d, len);
				t->st_raw_rx_copy += len;
			}
			t->raw_dst += len;
		}
		t->raw_left -= len;
		t->rx_expect++;
		return;
	}
	if (t->rx_frames_left == 0) {
		struct rdmany_wire_bhdr h;
		if (len < sizeof(h)) {
			if (t->established)
				lb_die(t, "a frame shorter than a burst header");
			else
				lb_prehello(t);
			return;
		}
		memcpy(&h, d, sizeof(h));
		if (h.magic != RDMANY_WIRE_MAGIC || h.len < sizeof(h) || h.len > RDMANY_LINK_BURST_MAX || (h.len & 15)) {
			if (t->established)
				lb_die(t, "a frame that is not a burst header (frames lost?)");
			else
				lb_prehello(t);
			return;
		}
		if (h.kind == TBK_HELLO) {
			lb_rx_hello(t, &h, d, len);
			return;
		}
		if (!t->established) {
			lb_prehello(t);         /* before the hello exchange nothing else counts */
			return;
		}
		if (h.stag != (uint32_t)t->peer_session) {
			lb_die(t, "a burst of another session");
			return;
		}
		if (h.fseq != t->rx_expect) {
			lb_die(t, "frames lost (burst out of sequence)");
			return;
		}
		if ((int32_t)(h.ack - t->peer_ack) > 0)
			t->peer_ack = h.ack;
		if (h.kind == TBK_ACK) {
			t->rx_expect++;
			return;
		}
		if (h.kind == TBK_BYE) {
			TBDBG(t, "the peer closed");
			lb_peer_reset(t);
			__atomic_store_n(&t->peer_session, 0, __ATOMIC_RELEASE);
			lb_quiet(t, "its goodbye");
			return;
		}
		if (h.kind != TBK_OPS) {
			lb_die(t, "a burst of unknown kind");
			return;
		}
		t->rx_frames_left = (h.len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
		t->rx_last_len = h.len - (t->rx_frames_left - 1) * RDMANY_LINK_FRAME;
		t->op_left = 0;
		t->op_pad = 0;
		t->op_kind = RDMANY_WIRE_OP_WRITE;
		t->rx_hops = (h.flags & TBW_F_ROUTED) ? h.hops : 0;
		cur += sizeof(h);
		avail -= sizeof(h);
	}
	if (len != (t->rx_frames_left > 1 ? RDMANY_LINK_FRAME : t->rx_last_len)) {
		lb_die(t, "a frame of unexpected length inside a burst");
		return;
	}
	while (avail) {
		if (t->rop_have) {
			/* the rest of a one-sided operation's header, begun in the frame before */
			uint32_t n = RDMANY_WIRE_ROP_LEN - t->rop_have < avail ? RDMANY_WIRE_ROP_LEN - t->rop_have : avail;
			memcpy(t->rop_buf + t->rop_have, cur, n);
			cur += n;
			avail -= n;
			t->rop_have += n;
			if (t->rop_have == RDMANY_WIRE_ROP_LEN) {
				t->rop_have = 0;
				lb_rma_begin(t);
				if (t->dead)
					return;
			}
			continue;
		}
		if (t->op_left == 0) {
			struct rdmany_wire_op op;
			if (avail < sizeof(op)) {
				lb_die(t, "a truncated operation");
				return;
			}
			memcpy(&op, cur, sizeof(op));
			if (op.type == RDMANY_WIRE_OP_RREQ || op.type == RDMANY_WIRE_OP_RRSP) {
				if (!t->rma_on) {
					lb_die(t, "a one-sided operation, which this end did not announce");
					return;
				}
				/* its 48 bytes of header, which may lie across this frame's end */
				uint32_t n = avail < RDMANY_WIRE_ROP_LEN ? avail : RDMANY_WIRE_ROP_LEN;
				memcpy(t->rop_buf, cur, n);
				cur += n;
				avail -= n;
				t->rop_have = n;
				if (n == RDMANY_WIRE_ROP_LEN) {
					t->rop_have = 0;
					lb_rma_begin(t);
					if (t->dead)
						return;
				}
				continue;
			}
			cur += sizeof(op);
			avail -= sizeof(op);
			if (op.type == RDMANY_WIRE_OP_RAW && op.len) {
				if (avail || t->rx_frames_left != 1) {
					lb_die(t, "a raw operation that does not end its burst");
					return;
				}
				lb_raw_begin(t, op.off, op.len);
				break;
			}
			if ((op.type == RDMANY_WIRE_OP_DGRAM || op.type == RDMANY_WIRE_OP_GIDANN) && op.len) {
				/* not a store into the window: handed on whole. In place when the frame holds it all (a
				 * datagram of up to 4,016 bytes at the head of a frame), else gathered (lb_dgram_in) */
				uint32_t pad = (16 - (op.len & 15)) & 15;
				if (avail >= op.len) {
					lb_dgram_in(t, op.type, cur, op.len);
					if (t->dead)
						return;
					cur += op.len;
					avail -= op.len;
					pad = avail < pad ? avail : pad;
					cur += pad;
					avail -= pad;
					continue;
				}
				t->op_kind = op.len <= sizeof(t->dg_buf) ? op.type : RDMANY_WIRE_OP_WRITE;
				t->op_dst = op.len <= sizeof(t->dg_buf) ? t->dg_buf : NULL;   /* too long: skipped */
				t->op_dst_set = 1;
				if (!t->op_dst && !t->st_dg_bad++)
					TBDBG(t, "an operation of type %u and %u bytes, longer than any datagram, skipped", op.type,
					      op.len);
				t->op_len = op.len;
				t->op_left = op.len;
				t->op_pad = pad;
				t->op_rma = 0;
				continue;
			}
			if (op.type != RDMANY_WIRE_OP_WRITE || !op.len) {
				lb_die(t, "an unknown operation");
				return;
			}
			int which;
			t->op_dst = lb_target(t, op.off, op.len, &which);
			t->op_dst_set = 1;
			if (!t->op_dst)         /* outside what this host opened to the peer: dropped, as an IOMMU would refuse it */
				lb_stray(t, op.off, op.len, "write", which);
			t->op_left = op.len;
			t->op_pad = (16 - (op.len & 15)) & 15;
			t->op_rma = 0;
			/* channel data: what keeps the progress thread's spin window open (never an acknowledgement,
			 * a keep-alive, a padding frame or a hello) */
			lb_activity(t);
			continue;
		}
		uint32_t n = avail < t->op_left ? avail : (uint32_t)t->op_left;
		if (t->op_rma) {
			lb_rma_data(t, cur, n);
			if (t->dead)
				return;
		} else if (t->op_dst) {
#ifdef RDMANY_TESTING
			if (!t->op_dst_set && !lb_test_no_guard()) {
				/* the suite's builds: the guard's check (a link given up, nothing applied) */
				lb_die(t, "a frame would be applied to a destination that its operation did not set (the op_dst "
				       "guard)");
				return;
			}
#endif
			lb_apply(t->op_dst, cur, n);
			t->op_dst += n;
		}
		cur += n;
		avail -= n;
		t->op_left -= n;
		if (t->op_left == 0) {
			uint32_t pad = avail < t->op_pad ? avail : t->op_pad;   /* padding never crosses a frame */
			cur += pad;
			avail -= pad;
			t->op_pad = 0;
			/* the operation's destination does not outlive it (the guard, at lb_rma_begin too) */
#ifdef RDMANY_TESTING
			if (!lb_test_stale_op_dst() && !lb_test_no_guard())
#endif
			t->op_dst = NULL;
			t->op_dst_set = 0;
			if (t->op_rma) {
				lb_rma_end(t);
				if (t->dead)
					return;
			} else if (t->op_kind != RDMANY_WIRE_OP_WRITE) {
				unsigned kind = t->op_kind;
				t->op_kind = RDMANY_WIRE_OP_WRITE;
				lb_dgram_in(t, kind, t->dg_buf, t->op_len);
				if (t->dead)
					return;
			}
		}
	}
	t->rx_expect++;
	if (--t->rx_frames_left == 0 && (t->op_left || t->rop_have))
		lb_die(t, "a burst that ends inside an operation");
}

/* The link's reading of this end's transmit side (tx_state), and the most frames seen waiting, for the statistics:
 * 0, or -1 when the link cannot tell. The process's figure is compared on its own: a reset of it (rdmany_debug_helper_stats)
 * leaves this endpoint's figure as it was. Lock held. */
static int lb_tx_reading(struct lb_ep *t, uint64_t *left, uint32_t *pending)
{
	uint64_t m;

	if (!t->lops->tx_state || t->lops->tx_state(t->link, left, pending))
		return -1;
	if (*pending > t->st_pending_max)
		t->st_pending_max = *pending;
	m = atomic_load_explicit(&lb_g_pending_max, memory_order_relaxed);
	while (*pending > m && !atomic_compare_exchange_weak_explicit(&lb_g_pending_max, &m, *pending, memory_order_relaxed,
								      memory_order_relaxed))
		;
	return 0;
}

/* May a frame that only says "this end is here" go now: a hello toward a peer not known yet, a keep-alive or a
 * keep-awake acknowledgement, a padding frame? Not while a frame of this end still waits in the link: one more would
 * only queue behind it and tell the peer nothing the first will not; and frames left waiting toward a peer that
 * takes none (gone, its lane torn down) or behind a stalled transmit ring are what an AMD router must not be left
 * with when its peer departs (the stock driver tears its path down over them: item f of the Linux device note left
 * 16 such single frames, a hello every 20 ms having filled the Linux link's 16 slots for them). One at a time is
 * enough for the peer's next process: it finds that one queued when its paths come up (f3b). 1: nothing waits;
 * 0: something does; -1: the link cannot tell (no tx_state). Lock held. */
static int lb_tx_clear(struct lb_ep *t)
{
	uint64_t left;
	uint32_t pending;

	if (lb_tx_reading(t, &left, &pending))
		return -1;
#ifdef RDMANY_TESTING
	/* RDMANY_TEST_TB_BLIND=1, the suite's build only: the reading is made (and counted, tx_pending_max) but this end
	 * acts as on a link that cannot tell (a Mac's), so that the emulated Linux link stands for one */
	if (lb_test_flag("RDMANY_TEST_TB_BLIND"))
		return -1;
#endif
	return pending == 0;
}

/* A new session for this end, as a process that started again would have: the peer, when it next hears this end,
 * takes it for a restart (lb_rx_hello) and gives up what was under way between them, as this end has. Bursts carry
 * the low half of the session: it differs from the old one's. The control page's generation is kept: the
 * transport must not take this for a manager that restarted. Lock held. */
static void lb_new_session(struct lb_ep *t)
{
	uint64_t old = t->session, s = old;

	for (uint64_t k = 1; !s || (uint32_t)s == (uint32_t)old; k++)
		s = (old ^ now_ns() ^ k) * 0x9E3779B97F4A7C15ull;
	t->session = s;
	t->hello_dirty = 1;
}

/* Nothing came from the peer for the keep-alive's time-out, and the link reports no fault: anything it reports
 * (on Linux the lane's own state, which the kernel ends when the cable or the host interface goes or root tears
 * the lane down; a descriptor in error; frames lost or damaged) has given the link up before this point, in the
 * same pass (lb_rx). One decision for every way a healthy lane falls silent:
 *   - the peer's process is gone (killed, crashed): only the simulated link can tell, the kernel's lanes and the
 *     Mac's cable cannot;
 *   - it lives and is silent: stopped as a whole (a stop signal, a debugger, a suspended machine), or its frames
 *     do not leave its host (the AMD kept-lane transmit stall: a kept ring whose count of frames does not match a
 *     new receive ring's grant waits for the next credit sync);
 *   - the path between the two lanes broke without either kernel noticing.
 * In none of these is this end's lane at fault, and in each a peer may be heard on it again: the peer's next
 * process, or the same one going on. So the peer is given up and the link is kept. What was under way fails (the
 * transport ends the channels toward the peer at their next look, as for a peer that restarted); this end takes a
 * new session, so that a peer that was only silent learns, when it hears this end again, that what was under way
 * between them is gone; the next hello exchange brings the link up with whoever answers. Nothing is asked of the
 * link driver: the lane, its rings and paths stay as they are, frames still queued toward the peer included (what
 * becomes of a lane is decided by the kernel's rules when its owner releases it, never here). Whoever asked to be
 * told of a lost peer is (rdmany_link_lost_hook: the provider's default policy stops the process there, as it did
 * when the link was given up). Lock held. */
static void lb_silence(struct lb_ep *t)
{
	if (t->lops->peer_gone && t->lops->peer_gone(t->link)) {
		/* the link itself knows the peer's process is gone: a new one may take its place */
		TBDBG(t, "the peer's process is gone");
		lb_peer_lost(t, "the peer's process is gone");
		lb_peer_reset(t);
		__atomic_store_n(&t->peer_session, 0, __ATOMIC_RELEASE);
		lb_void_header(t);
		lb_quiet(t, "its process is gone");
		return;
	}
	/* The words only (the decision is the same): whether this end's own frames still leave, where the link can
	 * say (tx_state; the Linux link). Nothing has left for half the time-out with frames waiting: the peer's lane
	 * or path is gone (a non-keeping peer's process ended: its paths went with its lane), or this end's own
	 * transmit side is stalled. They leave: the peer ended or stopped, or its own frames do not leave its host. */
	uint64_t now = now_ns(), none = 0;
	const char *why;
	char buf[320];

	if (!t->ka_moved) {
		why = "nothing heard from the peer for the keep-alive time-out, on a link that reports no fault (the peer "
		      "ended without a word, or it is stopped, or its frames do not leave its host)";
	} else if (now - t->ka_moved > t->ka_timeout_ns / 2) {
		snprintf(buf, sizeof(buf), "nothing heard from the peer for the keep-alive time-out, and none of this end's "
			 "frames has left its host for %llu ms either, on a link that reports no fault (the peer's lane or "
			 "the path to it is gone, or this end's transmit side is stalled)",
			 (unsigned long long)((now - t->ka_moved) / 1000000ull));
		why = buf;
	} else {
		why = "nothing heard from the peer for the keep-alive time-out while this end's frames leave, on a link that "
		      "reports no fault (the peer ended without a word, or it is stopped, or its frames do not leave its host)";
	}

	fprintf(stderr, "rdmany: tb %s port %u: the peer is taken for lost: %s; the link is kept for whoever answers next\n",
		t->link->spec, t->link->port, why);
	atomic_fetch_add_explicit(&lb_g_peers_lost, 1, memory_order_relaxed);
	atomic_compare_exchange_strong(&lb_g_peers_lost_ns, &none, now);
	t->st_silent++;
	lb_peer_lost(t, why);
	if (lb_test_silence_keeps()) {
		t->ka_heard = now;              /* (tests only) said again after another time-out, nothing reset */
		return;
	}
	lb_peer_reset(t);
	__atomic_store_n(&t->peer_session, 0, __ATOMIC_RELEASE);
	lb_void_header(t);
	lb_new_session(t);
	lb_quiet(t, "taken for lost after the keep-alive's silence");
}

/* Keep-alive, on links that ask for it and toward a peer that does the same:
 * a frame at least every period (an acknowledgement when nothing else went),
 * and the peer is taken for lost when nothing came for the time-out, the link
 * kept (lb_silence). It is what tells an end that its peer ended without a
 * word where the link cannot say so, and an end whose peer lives that the path
 * between them is gone (a relay host stopped): without it only a sender that
 * runs out of room would notice. Frames are counted, not timed: the clock is
 * read here only. Lock held. */
static void lb_keepalive(struct lb_ep *t)
{
	if (!t->ka_on || !t->established || t->dead || !(t->peer_features & RDMANY_WIRE_F_KEEPALIVE))
		return;
	if (++t->ka_tick & 63)
		return;
	uint64_t now = now_ns();
	if (!t->ka_heard || lb_rx_count(t) != t->ka_rx_seen) {
		t->ka_rx_seen = lb_rx_count(t);
		t->ka_heard = now;
	}
	if (!t->ka_sent || lb_tx_count(t) != t->ka_tx_seen) {
		t->ka_tx_seen = lb_tx_count(t);
		t->ka_sent = now;
	}
	int clear = -1;
	{
		uint64_t left;
		uint32_t pending;
		if (lb_tx_reading(t, &left, &pending) == 0) {
			clear = pending == 0;
			if (!t->ka_moved || !pending || left != t->ka_left) {
				t->ka_left = left;
				t->ka_moved = now;
			}
		}
	}
	if (now - t->ka_heard > t->ka_timeout_ns) {
		lb_silence(t);
		return;
	}
	/* not while a frame of this end waits in the link: it says the same when it leaves (lb_tx_clear) */
	if (now - t->ka_sent > t->ka_period_ns && clear != 0 && lb_send_ctl(t, TBK_ACK) == 0) {
		t->ka_tx_seen = lb_tx_count(t);
		t->ka_sent = now;
	}
}

/* A whole frame that carries nothing: an acknowledgement as long as a frame. A peer of any version takes it
 * for an acknowledgement; under stage R2 it takes no place in the sequence. 0, -EAGAIN (no room, or raw frames are
 * leaving), -EIO. Lock held. */
static int lb_send_pad(struct lb_ep *t)
{
	int r2 = lb_r2_on(t);
	struct rdmany_wire_bhdr h = { .magic = RDMANY_WIRE_MAGIC, .kind = TBK_ACK, .fseq = t->tx_fseq, .ack = t->rx_expect,
			     .len = RDMANY_LINK_FRAME, .stag = (uint32_t)t->session };

	if (t->raw_tx)
		return -EAGAIN;
	/* never into the part of the peer's window that real traffic and acknowledgements need */
	if (!lb_hwfc(t) && (uint32_t)(t->tx_fseq - t->peer_ack) + 1 + 2 * LB_RESERVE > t->peer_window)
		return -EAGAIN;
	if (r2) {
		h.flags = TBW_F_SUM | TBW_F_NOSEQ;
		h.raw_len = lb_r2_sum(t, &h, t->pad + sizeof(h), RDMANY_LINK_FRAME - sizeof(h));
	}
	memcpy(t->pad, &h, sizeof(h));
	int rc = t->lops->tx_ctl(t->link, t->pad, RDMANY_LINK_FRAME);
	if (rc == -EAGAIN)
		return rc;
	if (rc) {
		lb_die(t, "the link refused a frame");
		return -EIO;
	}
	if (r2)
		t->r2.tx_noseq++;
	else
		t->tx_fseq++;
	t->ack_sent = t->rx_expect;
	t->st_warm++;
	return 0;
}

/* The link's host interface dozes when no frame passes: while the application polls, an acknowledgement
 * leaves when nothing else has for the period the link states. The peer takes it as any acknowledgement.
 * Only while the application polls (the gate below): when it does not, nobody is there to gain from a path
 * kept awake. Lock held. */
static void lb_keepawake(struct lb_ep *t)
{
	if ((!t->kw_period_ns && !t->warm_bps) || !t->established || t->dead)
		return;
	if (++t->kw_tick & 31)
		return;
	uint64_t now = now_ns();
	if (t->warm_bps) {
		/* What the application's own traffic lacks of the rate, in whole frames. Nothing is made up for
		 * the time it did not poll: a burst of padding in front of its next message would cost it more
		 * than a cool path. */
		uint64_t dt = now - t->warm_last, own = t->st_tx_bytes - t->warm_seen;
		t->warm_last = now;
		t->warm_seen = t->st_tx_bytes;
		if (dt > 200000)
			t->warm_credit = 0;
		else
			t->warm_credit += (int64_t)(t->warm_bps * dt / 1000000000ull) - (int64_t)own;
		if (t->warm_credit > 2 * (int64_t)RDMANY_LINK_FRAME)
			t->warm_credit = 2 * (int64_t)RDMANY_LINK_FRAME;
		if (t->warm_credit < -64 * (int64_t)RDMANY_LINK_FRAME)
			t->warm_credit = -64 * (int64_t)RDMANY_LINK_FRAME;
		while (t->warm_credit >= (int64_t)RDMANY_LINK_FRAME && lb_tx_clear(t) != 0 && lb_send_pad(t) == 0)
			t->warm_credit -= RDMANY_LINK_FRAME;
		if (t->dead || !t->kw_period_ns)
			return;
	}
	/* Only while the owner polls: these 32 calls came within four periods. The links' helper threads call in for
	 * an application asleep on a completion channel about once a millisecond, and a process that sleeps between
	 * its polls is not waiting on the path either: neither keeps the link busy (a laptop on battery). The
	 * clock restarts at the first look after the polls resume, so a frame leaves a period after that at the
	 * soonest. */
	uint64_t span = now - t->kw_calls_at;
	t->kw_calls_at = now;
	if (span >= 4 * t->kw_period_ns) {
		t->kw_sent = 0;
		t->st_kw_idle++;
		return;
	}
	if (!t->kw_sent || lb_tx_count(t) != t->kw_tx_seen) {
		t->kw_tx_seen = lb_tx_count(t);
		t->kw_sent = now;
		return;
	}
	if (now - t->kw_sent > t->kw_period_ns && lb_tx_clear(t) != 0 && lb_send_ctl(t, TBK_ACK) == 0) {
		t->kw_tx_seen = lb_tx_count(t);
		t->kw_sent = now;
		t->st_kw++;
	}
}

/* ---- reliable link, stage R2: receive, ask, send again, timers ------------------------- */

/* The link given up after too many tries, with the words. Lock held. */
static void lb_r2_give_up(struct lb_ep *t, const char *what, uint32_t at, uint32_t times)
{
	char buf[320];

	snprintf(buf, sizeof(buf), "stage R2: %s %u, %u times in a row, more than RDMANY_LINK_R2_RETRIES (%u) allows", what,
		 at, times, t->r2.retries);
	lb_die(t, buf);
}

/* The oldest unit is to be sent again: one more try against it. A reliable queue pair whose message was not taken
 * reads the count (link_over); beyond the link's own count the link is given up. Lock held. */
static void lb_r2_try(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;

	r->fails++;
	if (r->fails <= 8) {
		uint64_t own = r->owners[r->tail % r->frames];
		atomic_fetch_add_explicit(&r->over[r->fails - 1], 1, memory_order_relaxed);
		for (unsigned b = 0; own; b++, own >>= 1)
			if (own & 1)
				atomic_fetch_add_explicit(&r->over_own[b][r->fails - 1], 1, memory_order_relaxed);
	}
	if (r->fails > r->retries)
		lb_r2_give_up(t, "this end's frames were reported lost from frame", r->tail, r->fails);
}

/* Ask the peer to send again from the first frame this end lacks: a frame outside the sequence, checked, numbered.
 * Lock held. */
static void lb_r2_nak(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;
	struct rdmany_wire_bhdr h = { .magic = RDMANY_WIRE_MAGIC, .kind = TBK_ACK, .flags = TBW_F_NAK | TBW_F_NOSEQ | TBW_F_SUM,
			     .fseq = r->nak_serial + 1, .ack = t->rx_expect, .len = sizeof(h), .stag = (uint32_t)t->session };
	int rc;

	if (t->dead)
		return;
	h.raw_len = lb_r2_sum(t, &h, NULL, 0);
	rc = t->lops->tx_ctl(t->link, &h, sizeof(h));
	if (rc == -EAGAIN) {
		r->nak_owed = 1;
		return;
	}
	if (rc) {
		lb_die(t, "the link refused a frame");
		return;
	}
	r->nak_serial++;
	r->nak_owed = 0;
	r->nak_ns = now_ns();
	r->arrived = 0;
	r->tx_noseq++;
	r->st_naks_out++;
	t->ack_sent = t->rx_expect;
}

/* A loss: what came after the last unit taken is given up, the peer is asked to send again from there, and frames
 * are let pass until it does (lb_r2_frame). A loss found while already waiting (the unit sent again came damaged)
 * asks again at once, and counts against the link. Lock held. */
static void lb_r2_loss(struct lb_ep *t, const char *why)
{
	struct lb_r2 *r = &t->r2;

	r->want = r->got = r->skip = 0;
	r->bad = 0;
	r->st_losses++;
	atomic_fetch_add_explicit(&lb_g_r2_losses, 1, memory_order_relaxed);
	if (!r->discard) {
		r->discard = 1;
		r->nak_rounds = 0;
	} else if (++r->nak_rounds > r->retries) {
		lb_r2_give_up(t, "the peer's frames came lost or damaged from frame", t->rx_expect, r->nak_rounds);
		return;
	}
	TBDBG(t, "stage R2: %s: the peer is asked to send again from frame %u", why, t->rx_expect);
	if (t->lops->rx_rewind)
		t->lops->rx_rewind(t->link, t->rx_expect);
	lb_r2_nak(t);
}

/* The peer sends again from the frame this end lacks: what follows is in order again. */
static void lb_r2_resync(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;

	if (!r->discard)
		return;
	r->discard = 0;
	r->nak_rounds = 0;
	r->ack_now = 1;
	r->st_resyncs++;
	TBDBG(t, "stage R2: the peer sent again from frame %u: in order again", t->rx_expect);
}

/* Is (d, len) the first frame of a unit this end may take, under stage R2? *h gets its header. A hello must name
 * the peer's session; anything else must carry its tag and its check, and be an operation, a goodbye, or a frame
 * outside the sequence (an acknowledgement, a padding frame, a request to send again). */
static int lb_r2_head(const struct lb_ep *t, const uint8_t *d, uint32_t len, struct rdmany_wire_bhdr *h)
{
	if (len < sizeof(*h))
		return 0;
	memcpy(h, d, sizeof(*h));
	if (h->magic != RDMANY_WIRE_MAGIC || h->len < sizeof(*h) || h->len > RDMANY_LINK_BURST_MAX || (h->len & 15) ||
	    len != (h->len > RDMANY_LINK_FRAME ? RDMANY_LINK_FRAME : h->len))
		return 0;
	if (h->kind == TBK_HELLO) {
		struct rdmany_wire_hello m;
		if (h->len != RDMANY_WIRE_HELLO_LEN)
			return 0;
		memcpy(&m, d + sizeof(*h), sizeof(m));
		return m.session && m.session == t->peer_session;
	}
	if (h->stag != (uint32_t)t->peer_session || !(h->flags & TBW_F_SUM) || (h->flags & TBW_F_RAW))
		return 0;
	if (h->flags & TBW_F_NOSEQ)
		return h->kind == TBK_ACK && h->len <= RDMANY_LINK_FRAME;
	return h->kind == TBK_OPS || h->kind == TBK_BYE;
}

/* A frame outside the sequence, checked: its acknowledgement, and a request to send again if it is one. Lock held. */
static void lb_r2_noseq(struct lb_ep *t, const struct rdmany_wire_bhdr *h)
{
	struct lb_r2 *r = &t->r2;

	r->rx_noseq++;
	r->st_noseq++;
	r->heard = 1;
	if ((int32_t)(h->ack - t->peer_ack) > 0 && (int32_t)(t->tx_fseq - h->ack) >= 0)
		t->peer_ack = h->ack;
	lb_r2_trim(t);
	if (!(h->flags & TBW_F_NAK)) {
		/* An acknowledgement's fseq is what its sender had sent in sequence. Waiting for frames from rx_expect,
		 * and that is rx_expect: nothing of the sequence was lost (the damaged frame was one outside it, an
		 * acknowledgement); in order again. */
		if (r->discard && h->fseq == t->rx_expect)
			lb_r2_resync(t);
		return;
	}
	if (r->nak_known && (int32_t)(h->fseq - r->nak_last) <= 0)
		return;                         /* one served already (a copy on another lane, or an older one) */
	r->nak_known = 1;
	r->nak_last = h->fseq;
	r->st_naks_in++;
	r->nak_since = 1;
	/* nothing of this end's from there is unacknowledged: a request older than what the peer acknowledged since,
	 * or for what is not sent yet (then an acknowledgement says how far this end is: the peer's wait ends) */
	if ((int32_t)(h->ack - r->tail) < 0 || (int32_t)(t->tx_fseq - h->ack) <= 0) {
		if (h->ack == t->tx_fseq)
			r->ack_now = 1;
		return;
	}
	if (r->resend_due && r->resend_cont) {
		/* the rest of a round is owed: it goes on, from further on if the peer has that much; a request from
		 * before is the peer's from before it got the round, or a loss in it, which it asks for again while it
		 * waits */
		if ((int32_t)(h->ack - r->resend_at) > 0)
			r->resend_at = h->ack;
		return;
	}
	r->resend_due = 1;                      /* a try counts when the round goes (lb_r2_service) */
	r->resend_at = h->ack;
}

#ifdef RDMANY_TESTING
static _Atomic int lb_g_test_greedy;    /* rdmany_debug_r2_greedy: 1 armed, 2 once the peer's window has filled */
#endif

/* Tests: from now on this process takes one unit of its peers' writes per round and asks for the rest, as the
 * protection review's L17 describes; the first time it lets the peer's window fill (100 ms) first. 0, or -1 outside
 * the suite's build of the library (RDMANY_TESTING), where it does nothing. */
int rdmany_debug_r2_greedy(int on);
int rdmany_debug_r2_greedy(int on)
{
#ifdef RDMANY_TESTING
	atomic_store(&lb_g_test_greedy, on ? 1 : 0);
	return 0;
#else
	(void)on;
	return -1;
#endif
}

/* A unit checked and next in sequence: its frames go to lb_frame, which applies them as it does on a stage R1 link.
 * Lock held. */
static void lb_r2_take(struct lb_ep *t, const uint8_t *u, uint32_t len)
{
	for (uint32_t k = 0, n = lb_frames_of(len); k < n && !t->dead; k++)
		lb_frame(t, u + (size_t)k * RDMANY_LINK_FRAME, k + 1 < n ? RDMANY_LINK_FRAME : len - k * RDMANY_LINK_FRAME);
	t->r2.heard = 1;
#ifdef RDMANY_TESTING
	/* tests (rdmany_debug_r2_greedy, the suite's build only) */
	struct rdmany_wire_bhdr h;
	int greedy = atomic_load_explicit(&lb_g_test_greedy, memory_order_relaxed);
	memcpy(&h, u, sizeof(h));
	if (greedy && h.kind == TBK_OPS && !t->dead && lb_r2_on(t) && !t->r2.discard) {
		if (greedy == 1) {
			/* the first time, the peer's window fills meanwhile: 100 ms, or RDMANY_TEST_R2_GREEDY_FILL_MS (a
			 * host that runs this thread late, made certain: r2-one-unit-per-round-given-up's probes) */
			const char *fv = getenv("RDMANY_TEST_R2_GREEDY_FILL_MS");
			long fms = fv && *fv ? atol(fv) : 100;
			struct timespec fill = { fms / 1000, fms % 1000 * 1000000L };
			nanosleep(&fill, NULL);
			atomic_store(&lb_g_test_greedy, 2);
		}
		lb_r2_loss(t, "tests: a peer that takes one unit per round (rdmany_debug_r2_greedy)");
		t->greedy_skip = 1;             /* the rest of what came with this unit passes, up to the next round */
		t->greedy_last = h.fseq;
	}
#endif
}

/* All the frames of a unit are here: checked, then taken, or let pass if it was taken before. Lock held. */
static void lb_r2_gathered(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;
	struct rdmany_wire_bhdr h;

	r->want = r->got = 0;
	memcpy(&h, r->stage, sizeof(h));
	if (r->bad || !lb_r2_sum_ok(t, &h, r->stage + sizeof(h), r->unit_len - sizeof(h))) {
		r->st_badsum++;
		lb_r2_loss(t, "a unit came damaged or incomplete");
		return;
	}
	lb_r2_resync(t);
	if ((int32_t)(h.fseq - t->rx_expect) < 0) {
		r->st_dups++;
		atomic_fetch_add_explicit(&lb_g_r2_dups, 1, memory_order_relaxed);
		r->ack_now = 1;
		return;
	}
	lb_r2_take(t, r->stage, r->unit_len);
}

/* The length the next frame must have inside the unit being gathered or let pass; 0: a unit's first is due. */
static uint32_t lb_r2_due(const struct lb_r2 *r)
{
	uint32_t left;

	if (r->want)
		left = r->unit_len - r->got * RDMANY_LINK_FRAME;
	else if (r->skip)
		left = r->skip;
	else
		return 0;
	return left > RDMANY_LINK_FRAME ? RDMANY_LINK_FRAME : left;
}

/* One frame under stage R2, or a damaged one (d NULL): the receive path's gate (see the head of this file). Units
 * are gathered whole, checked, and handed to lb_frame in sequence and once each. Lock held. */
static void lb_r2_frame(struct lb_ep *t, const uint8_t *d, uint32_t len)
{
	struct lb_r2 *r = &t->r2;
	uint32_t due = lb_r2_due(r), n;
	struct rdmany_wire_bhdr h;
	int32_t at;

	r->arrived++;
	if (!d) {
		r->st_damaged++;
		atomic_fetch_add_explicit(&lb_g_r2_damaged, 1, memory_order_relaxed);
	}
	/* a hello of another session, not of the length the frame due must have: the peer started over (the rule
	 * of a raw frame, lb_frame): what was under way is dropped, and the hello is taken as on a stage R1 link */
	if (d && len == RDMANY_WIRE_HELLO_LEN && len != due && lb_other_hello(t, d, len)) {
		r->want = r->got = r->skip = 0;
		r->bad = 0;
		r->discard = 0;
		lb_frame(t, d, len);
		return;
	}
	if (r->skip) {
		/* the rest of a unit let pass (it holds the byte count left) */
		r->skip = r->skip > RDMANY_LINK_FRAME ? r->skip - RDMANY_LINK_FRAME : 0;
		return;
	}
	if (r->want) {
		if (!d || len != due)
			r->bad = 1;
		else
			memcpy(r->stage + (size_t)r->got * RDMANY_LINK_FRAME, d, len);
		if (++r->got == r->want)
			lb_r2_gathered(t);
		return;
	}
	/* where a unit begins */
	if (!d) {
		if (!r->discard)
			lb_r2_loss(t, "a frame came damaged");
		return;
	}
	if (!lb_r2_head(t, d, len, &h)) {
		if (!r->discard)
			lb_r2_loss(t, "a frame that begins no unit where one must begin (frames lost?)");
		return;
	}
	if (h.flags & TBW_F_NOSEQ) {
		if (!lb_r2_sum_ok(t, &h, d + sizeof(h), len - sizeof(h))) {
			r->st_badsum++;
			if (!r->discard)
				lb_r2_loss(t, "a frame outside the sequence whose check fails");
			return;
		}
		lb_r2_noseq(t, &h);
		return;
	}
	n = lb_frames_of(h.len);
	at = (int32_t)(h.fseq - t->rx_expect);
	if (at > 0) {
		/* beyond the next unit: frames were lost. While this end waits: frames the peer sent before it sent
		 * again (their later frames begin no unit, and pass too) */
		if (!r->discard)
			lb_r2_loss(t, "frames lost (a unit beyond the next one)");
		return;
	}
	if (at < 0 && (uint32_t)-at < n) {
		if (!r->discard)
			lb_r2_loss(t, "a unit across the next frame");
		return;
	}
	if (at < 0 && !r->discard) {
		/* sent again, and taken before: let it pass, and say again what was taken */
		r->skip = h.len - len;
		r->st_dups++;
		atomic_fetch_add_explicit(&lb_g_r2_dups, 1, memory_order_relaxed);
		r->ack_now = 1;
		return;
	}
	/* the next unit; or, while this end waits, one at or before the frame it lacks: the peer sends again. A
	 * hello is not checked (the session it names is the peer's own: lb_r2_head) */
	if (h.kind == TBK_HELLO || n == 1) {
		if (h.kind != TBK_HELLO && !lb_r2_sum_ok(t, &h, d + sizeof(h), len - sizeof(h))) {
			r->st_badsum++;
			lb_r2_loss(t, "a unit whose check fails");
			return;
		}
#ifdef RDMANY_TESTING
		if (t->greedy_skip && h.kind != TBK_HELLO) {
			/* tests (rdmany_debug_r2_greedy): what follows the unit taken passes, up to the frame that begins the
			 * next round (a step back in the sequence) */
			if ((int32_t)(h.fseq - t->greedy_last) > 0) {
				t->greedy_last = h.fseq;
				return;
			}
			t->greedy_skip = 0;
		}
#endif
		lb_r2_resync(t);
		if (at < 0) {
			r->st_dups++;
			atomic_fetch_add_explicit(&lb_g_r2_dups, 1, memory_order_relaxed);
			r->ack_now = 1;
			return;
		}
		lb_r2_take(t, d, len);
		return;
	}
	r->want = n;
	r->got = 1;
	r->bad = 0;
	r->unit_len = h.len;
	memcpy(r->stage, d, len);
}

/* While units are sent again the burst under construction is set aside: the link lends one space at a time, and
 * the units sent again go before it. Lock held. */
static void lb_r2_park(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;

	if (!t->burst)
		return;
	memcpy(r->park, t->burst, t->burst_len);
	r->park_len = t->burst_len;
	r->parked = 1;
	t->lops->tx_put(t->link, t->burst, 0);
	t->burst = NULL;
}

/* The burst set aside, in a new space of the link. If the link or the peer goes meanwhile it goes with them, as
 * lb_flush drops a burst then. Lock held. */
static void lb_r2_unpark(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;
	struct lb_wait w = { 0, 0, 0 };

	if (!r->parked)
		return;
	r->parked = 0;
	while (!t->dead && t->established) {
		size_t cap = 0;
		uint8_t *b;
		if (t->lops->tx_want)
			t->lops->tx_want(t->link, r->park_len);
		b = t->lops->tx_get(t->link, &cap);
		if (b && cap >= r->park_len) {
			size_t most = lb_burst_most(t);
			memcpy(b, r->park, r->park_len);
			t->burst = b;
			t->burst_len = r->park_len;
			t->burst_cap = cap < most ? cap : most;
			if (t->burst_cap < t->burst_len)
				t->burst_cap = t->burst_len;
			return;
		}
		if (b)
			t->lops->tx_put(t->link, b, 0);
		if (lb_wait(t, &w))
			break;
	}
}

/* One unit of the store sent again as it left the first time. 0; 1: no room in the link now (nothing sent: the round
 * owes the rest, and goes on at a later pass, never waiting here with the back end's lock held); -1: the link
 * refused it (given up). Lock held. */
static int lb_r2_send_unit(struct lb_ep *t, uint32_t f, uint32_t len)
{
	uint32_t n = lb_frames_of(len);
	int rc;

	if (t->lops->tx_want)
		t->lops->tx_want(t->link, len); /* (says "sent again" to a driver of several lanes: it goes on the home lane) */
	if (n == 1) {
		if ((rc = t->lops->tx_ctl(t->link, lb_r2_slot(t, f), len)) == -EAGAIN)
			return 1;
		if (rc) {
			lb_die(t, "the link refused a frame");
			return -1;
		}
		return 0;
	}
	size_t cap = 0;
	uint8_t *b = t->lops->tx_get(t->link, &cap);
	if (!b)
		return 1;
	if (cap < len) {
		t->lops->tx_put(t->link, b, 0);
		return 1;
	}
	for (uint32_t k = 0; k < n; k++)
		memcpy(b + (size_t)k * RDMANY_LINK_FRAME, lb_r2_slot(t, f + k), k + 1 < n ? RDMANY_LINK_FRAME : len - k * RDMANY_LINK_FRAME);
	if ((rc = t->lops->tx_put(t->link, b, len)) == -EAGAIN) {
		t->lops->tx_put(t->link, b, 0);
		return 1;
	}
	if (rc) {
		lb_die(t, "the link refused a burst");
		return -1;
	}
	return 0;
}

/* Send again the units from frame `from` on, `most` of them at most, in order and as they were. What the peer has
 * acknowledged is passed over. A pass never waits for room in the link, sends LB_R2_ROUND_FRAMES at most, and at a
 * position that may not send first lets no more than LB_AMD_INFLIGHT frames wait in the transmit path: the rest is
 * owed (resend_cont), nothing new leaves in sequence before it (lb_r2_behind), and it goes at the next pass of the
 * helper or of a caller (lb_r2_service). So a round holds the back end's lock for a pass's copies only, whatever the
 * peer does (the protection review, L17 and N5), and a peer that asks for a round and leaves finds little pending at
 * an AMD router. Lock held. */
static void lb_r2_round(struct lb_ep *t, uint32_t from, uint32_t most, int cont)
{
	struct lb_r2 *r = &t->r2;
	uint32_t f, units = 0;

	if (r->busy || !lb_r2_on(t))
		return;
	lb_r2_trim(t);
	f = (int32_t)(from - r->tail) < 0 ? r->tail : from;
	if (f == t->tx_fseq)
		return;
	r->busy = 1;
	if (!cont && most > 1) {
		if (r->resend_cont)
			r->resend_due = r->resend_cont = 0;     /* this round covers the rest of the one cut short */
		r->round_go_ns = now_ns();
		r->recover = t->tx_fseq;
		r->recovering = 1;
	}
	if (!cont) {                            /* (the rest of a round cut short is not another round) */
		r->st_rounds++;
		atomic_fetch_add_explicit(&lb_g_r2_rounds, 1, memory_order_relaxed);
		TBDBG(t, "stage R2: frames %u to %u sent again%s (unit of %u bytes at %u; acknowledged %u; this end takes from "
		      "%u%s%s)", f, t->tx_fseq - 1, most == 1 ? ", the first unit alone" : "", r->ulen[f % r->frames], f,
		      t->peer_ack, t->rx_expect, r->discard ? ", waiting for a resend" : "", r->want ? ", gathering a unit" : "");
	}
	lb_r2_park(t);
	uint32_t pass = 0, punits = 0;
	int amd = (t->link->caps & RDMANY_LINK_CAP_NO_SEND_FIRST) && t->lops->tx_state;
	while (f != t->tx_fseq && units < most && !t->dead && t->established) {
		uint32_t len = r->ulen[f % r->frames], n;
		if (!len) {
			lb_die(t, "stage R2: asked to send again from a frame that begins no unit");
			break;
		}
		n = lb_frames_of(len);
		if ((int32_t)(t->peer_ack - (f + n)) < 0) {
			uint64_t left;
			uint32_t pending;
			int rc = 1;
			if (!(pass && pass + n > LB_R2_ROUND_FRAMES) && !(r->pass_units && punits >= r->pass_units) &&
			    !(amd && !t->lops->tx_state(t->link, &left, &pending) && pending && pending + n > LB_AMD_INFLIGHT))
				rc = lb_r2_send_unit(t, f, len);
			if (rc < 0)
				break;
			if (rc > 0) {
				/* the pass's share is sent, the AMD cap is reached, or the link has no room now: the rest at a
				 * later pass (lb_r2_service) */
				r->resend_due = 1;
				r->resend_cont = 1;
				r->resend_at = f;
				r->st_cut += units != 0;
				break;
			}
			pass += n;
			punits++;
			r->st_resent += n;
			atomic_fetch_add_explicit(&lb_g_r2_resent, n, memory_order_relaxed);
			units++;
		}
		f += n;
	}
	lb_r2_unpark(t);
	r->busy = 0;
	if (!units)
		return;                         /* nothing left (no room, or all acknowledged): the time-out runs on */
	r->sent_ns = 0;                         /* the time-out starts again at the next look */
	if (!lb_hwfc(t)) {
		r->round_ns = now_ns();         /* (lb_r2_service: the next round toward such a link waits) */
		r->moved = 0;
	}
}

/* What the receive path left owed: a request that could not leave, an acknowledgement, units to send again. Not
 * while units are being sent again: that caller's loop goes on, and serves it after. Lock held. */
static void lb_r2_service(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;

	if (!lb_r2_on(t) || r->busy || t->dead)
		return;
	lb_r2_trim(t);
	if (r->nak_owed)
		lb_r2_nak(t);
	if (r->ack_now && lb_send_ctl(t, TBK_ACK) == 0) {
		r->ack_now = 0;
		r->ack_since = 0;
	}
	if (r->resend_due) {
		int cont = r->resend_cont;
		uint64_t now = now_ns();
		/* A round at the peer's request goes at once when the peer has acknowledged all that this end had sent
		 * when the last round began (a new loss); otherwise one per time-out. Each request makes a round from its
		 * frame to the last unit sent, and the peer chooses the requests: one that acknowledged a unit per round
		 * would have had the whole kept window sent again at each of its requests (the protection review, L17).
		 * The rest of a round cut short is not a request. */
		if (!cont && r->recovering && (int32_t)(t->peer_ack - r->recover) < 0 && now - r->round_go_ns < r->rto_ns) {
			r->st_held++;
			return;
		}
		/* Toward a link that does not hold frames back itself, a round waits until the peer has acknowledged
		 * more since the last one, or the first time-out has passed: what was sent again may still be unread in
		 * its ring, and more would overrun it (the window leaves room for one round: lb_window). */
		if (!cont && !lb_hwfc(t) && r->round_ns && !r->moved && now - r->round_ns < r->rto0_ns)
			return;
		if (cont && (t->link->caps & RDMANY_LINK_CAP_NO_SEND_FIRST) && t->lops->tx_state) {
			/* the AMD cap: the rest waits until its next unit fits beside what waits in the transmit path (the
			 * round's own test) */
			uint64_t left;
			uint32_t pending, len = r->ulen[r->resend_at % r->frames];
			if (len && !t->lops->tx_state(t->link, &left, &pending) && pending &&
			    pending + lb_frames_of(len) > LB_AMD_INFLIGHT)
				return;
		}
		r->resend_due = 0;
		r->resend_cont = 0;
		if (!cont) {
			/* one try against the oldest unit for each round at a request, not for each request: the peer
			 * repeats its request while it waits, and those held count nothing */
			lb_r2_try(t);
			if (t->dead)
				return;
		}
		lb_r2_round(t, r->resend_at, UINT32_MAX, cont);
	}
}

/* The timers of stage R2: the acknowledgement of what nothing else acknowledged, the request repeated while this end
 * waits, a unit not acknowledged in time. From the helper thread at each pass, and from the receive poll of a caller
 * (every 64th): one that waits for room holds the lock the helper would need. Lock held. */
static void lb_r2_tick(struct lb_ep *t, uint64_t now)
{
	struct lb_r2 *r = &t->r2;

	if (!lb_r2_on(t) || r->busy || t->dead)
		return;
	if (r->heard) {
		r->heard = 0;
		r->heard_ns = now;
	}
	if (r->nak_since) {
		r->nak_since = 0;
		r->nak_in_ns = now;
	}
	if (t->rx_expect != t->ack_sent) {
		if (!r->ack_since)
			r->ack_since = now;
		else if (now - r->ack_since >= LB_R2_ACK_NS && lb_send_ctl(t, TBK_ACK) == 0)
			r->ack_since = 0;
	} else {
		r->ack_since = 0;
	}
	/* The request, repeated while this end waits. Counted while the peer's frames still come (what it sends
	 * again is lost too); not while it is silent (gone or stopped: the keep-alive's business), and then only
	 * when nothing of this end's waits in the link. */
	if (r->discard && now - r->nak_ns >= LB_R2_NAK_NS) {
		if (r->arrived) {
			if (++r->nak_rounds > r->retries) {
				lb_r2_give_up(t, "the peer's frames came lost or damaged from frame", t->rx_expect, r->nak_rounds);
				return;
			}
			lb_r2_nak(t);
		} else if (lb_tx_clear(t) != 0) {
			lb_r2_nak(t);
		} else {
			r->nak_ns = now;
		}
		if (t->dead)
			return;
	}
	/* the oldest unit sent and not acknowledged */
	lb_r2_trim(t);
	if (r->tail == t->tx_fseq) {
		r->sent_ns = 0;
		return;
	}
	if (!r->sent_ns) {
		r->sent_ns = now;
		return;
	}
	if (now - r->sent_ns < r->rto_ns)
		return;
	if (r->nak_in_ns && now - r->nak_in_ns < 2 * LB_R2_NAK_NS) {
		/* the peer asked for what it lacks lately: its requests make the resends, and count the tries */
	} else if (r->heard_ns >= r->sent_ns + r->rto_ns / 2) {
		/* the peer lives and has not acknowledged it: lost, and the peer did not see the loss (the last frames
		 * went): all of them again, and it counts */
		lb_r2_try(t);
		if (t->dead)
			return;
		lb_r2_round(t, r->tail, UINT32_MAX, 0);
	} else if (lb_tx_clear(t) != 0) {
		/* the peer is silent: the oldest unit again, alone, not counted (its frames neither: t->st_probe_frames, on
		 * this time-out's path only) */
		uint64_t before = r->st_resent;

		r->st_probes++;
		atomic_fetch_add_explicit(&lb_g_r2_probes, 1, memory_order_relaxed);
		lb_r2_round(t, r->tail, 1, 0);
		t->st_probe_frames += r->st_resent - before;
	}
	r->sent_ns = now;
	r->rto_ns = r->rto_ns * 2 > LB_R2_RTO_MAX_NS ? LB_R2_RTO_MAX_NS : r->rto_ns * 2;
}

#ifdef RDMANY_TESTING
static _Atomic int lb_g_test_deaf;      /* rdmany_debug_rx_deaf */
/* rdmany_debug_link_hold: the milliseconds one link's helper is to hold its lock (taken by the first helper that looks),
 * and whether one holds it now */
static _Atomic unsigned lb_g_test_hold_ms;
static _Atomic int lb_g_test_holding;
#endif

/* Tests: from now on this process reads nothing that its peers send (its links' rings fill), while its timers and
 * keep-alive go on: a peer that stops consuming but is heard, as the protection review's N5 describes. 0, or -1
 * outside the suite's build of the library (RDMANY_TESTING), where it does nothing. */
int rdmany_debug_rx_deaf(int on);
int rdmany_debug_rx_deaf(int on)
{
#ifdef RDMANY_TESTING
	atomic_store(&lb_g_test_deaf, on ? 1 : 0);
	return 0;
#else
	(void)on;
	return -1;
#endif
}

/* Tests: the next link helper that looks takes its link's lock and holds it `ms` milliseconds, as a thread parked
 * inside the back end's lock (exit-lock-held: the walk at exit must not wait for it). rdmany_debug_link_holding: 1 while
 * a helper holds it. 0, or -1 outside the suite's build of the library, where it does nothing. */
int rdmany_debug_link_hold(unsigned ms);
int rdmany_debug_link_holding(void);
int rdmany_debug_link_hold(unsigned ms)
{
#ifdef RDMANY_TESTING
	atomic_store(&lb_g_test_hold_ms, ms);
	return 0;
#else
	(void)ms;
	return -1;
#endif
}

int rdmany_debug_link_holding(void)
{
#ifdef RDMANY_TESTING
	return atomic_load(&lb_g_test_holding);
#else
	return 0;
#endif
}

#ifdef RDMANY_TESTING
static void lb_test_hold(struct lb_ep *t)
{
	unsigned ms = atomic_exchange(&lb_g_test_hold_ms, 0);
	struct timespec nap = { 0, 1000000 };

	if (!ms || lb_lock(t))
		return;
	atomic_store(&lb_g_test_holding, 1);
	for (unsigned i = 0; i < ms && !atomic_load_explicit(&t->helper_stop, memory_order_relaxed); i++)
		nanosleep(&nap, NULL);
	atomic_store(&lb_g_test_holding, 0);
	lb_unlock(t);
}
#endif

/* Apply what arrived (at most `budget` frames), answer what is owed. Lock held. */
static void lb_rx_n(struct lb_ep *t, int budget)
{
	const uint8_t *d;
	uint32_t len;

#ifdef RDMANY_TESTING
	if (atomic_load_explicit(&lb_g_test_deaf, memory_order_relaxed))
		budget = 0;
#endif
	for (int n = 0; n < budget && !t->dead; n++) {
		int rc = t->lops->rx_next(t->link, &d, &len);
		if (rc == 0)
			break;
		if (rc == -EBADMSG) {
			/* a frame came damaged: under stage R2 a loss to make good; before the two ends know each
			 * other a frame that may be lost anyway; toward a peer without stage R2 the end of the link */
			if (lb_r2_on(t)) {
				lb_r2_frame(t, NULL, 0);
				continue;
			}
			atomic_fetch_add_explicit(&lb_g_r2_damaged, 1, memory_order_relaxed);
			t->r2.st_damaged++;
			if (!t->established)
				continue;
			lb_die(t, lb_r1_damaged_why(t));
			break;
		}
		if (rc < 0) {
			lb_die(t, "the link reported an error or lost frames");
			break;
		}
		if (lb_r2_on(t))
			lb_r2_frame(t, d, len);
		else
			lb_frame(t, d, len);
	}
	if (t->dead)
		return;
	if (t->r2.mine) {
		lb_r2_service(t);
		if (!(++t->r2.tick & 63))
			lb_r2_tick(t, now_ns());
		if (t->dead)
			return;
	}
	if (!t->established || t->hello_dirty) {
		uint64_t now = now_ns();
		int go = t->hello_dirty || now >= t->hello_due, blind = 0;
		if (go && !t->established) {
			/* Toward a peer not known yet, one hello at a time (lb_tx_clear): the next once the last has
			 * left. Where the link cannot tell, a hello that is owed (one heard to answer, a registration
			 * to announce) goes at once, as before, and an unasked one every LB_HELLO_BLIND_NS instead of
			 * every LB_HELLO_NS: one at a time cannot be had there, and that rate bounds what waits in
			 * this end's link toward a peer that takes none (077c71cc). Except while fewer than
			 * LB_HELLO_FAST hellos have gone since the link opened or the peer last departed: then an
			 * unasked one goes at LB_HELLO_NS. The first hello may be lost to a lane the peer does not
			 * hold yet (a module sinks frames toward a lane with no owner), and a peer that may not send
			 * first (an AMD position) waits to hear this end: it waited a second for the next (a Mac's
			 * ping-pong with the M5 as server: 1.03 s for 2,000 iterations, 0.04 s the other way,
			 * 2026-12-02). At most LB_HELLO_FAST - 1 more of this end's hellos than the one-second rule
			 * per open and per departure; none of the peer's frames. */
			if (t->quiet) {
				/* The peer has departed and this end's position may not send first (lb_quiet): no
				 * hello, periodic or owed, until the peer's next process says one; it may send first
				 * (a Mac, an Intel host). The link is still looked at once a period, for the
				 * statistics (what waits there is what a release would leave).
				 * OPEN: two ends that may both not send first (two AMD routers cabled together)
				 * would each wait for the other here after a departure, and the module's R1 holds
				 * them both at a new lane's start already. Not solved, as nothing like it is cabled
				 * today. Candidates: the end of the lower domain UUID sends first (the Linux link
				 * numbers its end from the two UUIDs: port 1 is the lower), carried as a hint
				 * beside the cap bit; or the module's send_first parameter set to 1 on one of
				 * the two hosts, an operator's choice that needs nothing here; or such an end
				 * sends one hello after a long silence of its peer, bounded. */
				if (now >= t->hello_due) {
					lb_tx_clear(t);
					t->hello_due = now + LB_HELLO_NS;
				}
				go = 0;
			} else {
				int clear = lb_tx_clear(t);
				blind = clear < 0;
				if (!clear)
					go = 0;
				else if (blind && !t->hello_dirty)
					go = now >= t->hello_last +
					     (t->hello_fast < t->hello_fast_max ? LB_HELLO_NS : LB_HELLO_BLIND_NS);
			}
		}
		if (go) {
			if (lb_send_ctl(t, TBK_HELLO) == 0) {
				t->hello_dirty = 0;
				t->hello_last = now;
				t->hello_fast += blind;
			}
			t->hello_due = now + LB_HELLO_NS;
		}
	}
	if (t->established && (uint32_t)(t->rx_expect - t->ack_sent) >= t->ack_thresh)
		lb_send_ctl(t, TBK_ACK);
	lb_keepalive(t);
}

static void lb_rx(struct lb_ep *t)
{
	lb_rx_n(t, LB_RX_BUDGET);
}

/* ---- backend operations ------------------------------------------------------------- */

static void lb_progress(struct rdmany_link_ep *ep, int commit)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	atomic_fetch_add_explicit(&t->calls, 1, memory_order_relaxed);
	if (lb_trylock(t))
		return;                         /* another thread is at it */
	if (commit && t->burst && t->burst_len > sizeof(struct rdmany_wire_bhdr))
		lb_flush(t);
	lb_rx(t);
	if (t->rma_on)
		lb_rma_serve(t);                /* answers owed to the peer's one-sided requests */
	lb_keepawake(t);
	lb_unlock(t);
}

/* The progress thread: while a peer may reach this end's memory by one-sided operations (a key exposed and a queue
 * pair that allows it) and has sent one in its session (lb_rma_armed), the helper applies what arrives at once,
 * whether the application calls or not, since a target program may wait on memory and call nothing (a GPU spinning on
 * a flag, ib_write_lat's last byte). The peer's first request is served by the helper's ordinary pass or by the
 * application's own calls: a peer that never sends one costs no polling thread. While the application calls, the
 * thread keeps off the lock: its calls serve the peer.
 * RDMANY_RMA_PROGRESS:
 *   adaptive (the default)  after the last activity it spins for RDMANY_RMA_SPIN_US (20,000), then naps
 *                           RDMANY_RMA_NAP_US (50) at a time for as long as it is armed: a write after a quiet spell
 *                           lands within a nap, at about 1 % of a processor and some 20,000 wake-ups a second.
 *                           RDMANY_RMA_NAP_MS=<ms> (1000, for instance) ends the naps after that long and goes back
 *                           to the helper's period (RDMANY_TB_HELPER_US): a quiet processor, and a first write after
 *                           a quiet spell that waits up to that period. RDMANY_RMA_SPIN_US=inf (or -1): it never
 *                           backs off while armed, a processor kept busy for the lowest latency after a quiet spell;
 *   spin                    the same as RDMANY_RMA_SPIN_US=inf;
 *   off                     the helper as before: a write lands within its period when the application calls nothing.
 * Activity is a request applied or channel data taken, never an acknowledgement, a keep-alive, a padding frame or a
 * hello: two armed hosts that exchange nothing do not keep each other spinning. */
#define LB_PROG_ADAPTIVE 0
#define LB_PROG_SPIN    1
#define LB_PROG_OFF     2
#define LB_PROG_SPIN_US 20000ull         /* the defaults of the three settings */
#define LB_PROG_NAP_US  50ull
#define LB_PROG_NAPS_MS 1000ull         /* RDMANY_RMA_NAP_MS when its value cannot be read (unset: for ever) */
#define LB_PROG_NAP_MAX_US 1000000ull    /* one nap a second at most */
#define LB_PROG_BUDGET  256              /* frames applied per hold of the lock while spinning */
#define LB_FOREVER      UINT64_MAX

/* A length of time from the environment, in units of unit_ns: unset or empty, def units; where forever_ok, "inf" or a
 * negative whole number (-1) is LB_FOREVER, and so is a number of units past what 64 bits of nanoseconds hold; anything
 * else that is not a whole number from 0 to max units is refused with a line, and def is used. */
static uint64_t lb_env_span_ns(const char *name, uint64_t def, uint64_t unit_ns, uint64_t max, int forever_ok)
{
	const char *v = getenv(name);
	char *end = NULL;
	long long x;

	if (!v || !*v)
		return def * unit_ns;
	if (forever_ok && !strcmp(v, "inf"))
		return LB_FOREVER;
	errno = 0;
	x = strtoll(v, &end, 0);
	if (end != v && !*end && !errno) {
		if (x < 0 && forever_ok)
			return LB_FOREVER;
		if (x >= 0 && (uint64_t)x <= max)
			return forever_ok && (uint64_t)x > LB_FOREVER / unit_ns ? LB_FOREVER : (uint64_t)x * unit_ns;
	}
	fprintf(stderr, "rdmany: %s=%s is not a whole number from 0 to %llu%s: %llu is used\n", name, v,
		(unsigned long long)max, forever_ok ? ", nor inf or -1" : "", (unsigned long long)def);
	return def * unit_ns;
}

/* The same in words for the closing statistics: "inf", or the number of units. */
static const char *lb_span_str(char *buf, size_t len, uint64_t ns, uint64_t unit_ns)
{
	if (ns == LB_FOREVER)
		snprintf(buf, len, "inf");
	else
		snprintf(buf, len, "%llu", (unsigned long long)(ns / unit_ns));
	return buf;
}

static uint64_t lb_thread_cpu_ns(void)
{
	struct timespec c;
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c))
		return 0;
	return (uint64_t)c.tv_sec * 1000000000ull + (uint64_t)c.tv_nsec;
}

/* While the application calls the library the helper only watches. When it
 * has not called for a period, the helper applies what arrived and lets
 * pending stores leave, and keeps at it as long as frames come in. While armed
 * for one-sided operations, it is the progress thread (above). */
/* The work of one helper pass for those who are not calling: a glue's (rdmany_link_pass_hook) and the verbs layer's
 * (rdmany_verbs_pass_hook: sends queued for want of room, verbs_front.c's g_queued, and queue pairs given their peer and not
 * up yet, g_unsettled). Outside the link's lock. 1 when anything was called. */
static int lb_pass_hooks(struct lb_ep *t)
{
	void (*hook)(const char *) = rdmany_link_pass_hook;
	void (*vhook)(void) = __atomic_load_n(&rdmany_verbs_pass_hook, __ATOMIC_RELAXED);	/* set by verbs_front.c, no lock */

	/* the hooks work for this link's queue pairs only (backend.h, rdmany_pass_link) */
	rdmany_pass_link = &t->ep;
	if (hook)
		hook(t->link->spec);
	if (vhook)
		vhook();
	rdmany_pass_link = NULL;
	return hook || vhook;
}

/* backend.h, helped: the endpoint's helper thread runs, and runs the hooks' pass for its queue pairs */
static int lb_helped(struct rdmany_link_ep *ep)
{
	struct lb_ep *t = (struct lb_ep *)ep;

	return t->helper_on && !atomic_load_explicit(&t->helper_stop, memory_order_relaxed);
}

/*
 * While a glue says a completion queue is armed (rdmany_link_armed: someone sleeps on its completion channel, and the
 * glue's pass raises the event), the helper naps RDMANY_LINK_EVENT_US instead of the link's period, so that a sleeper
 * learns of its completion within tens of microseconds rather than half a millisecond; with the thread's timer slack
 * at 1 us meanwhile (Linux), else the system's slack (50 us by default) is added to every short nap. A program that
 * never arms a queue keeps the link's period and its slack, as before.
 */
static void lb_helper_short(struct lb_ep *t, int on)
{
	uint64_t now = now_ns();

#if defined(__linux__)
	prctl(PR_SET_TIMERSLACK, on ? 1000UL : 0UL, 0, 0, 0);  /* 0: back to the thread's default */
#endif
	if (on) {
		t->hp_short_since = now;
	} else if (t->hp_short_since) {
		t->hp_short_ns += now - t->hp_short_since;
		t->hp_short_since = 0;
	}
}

/* A nap of the link's period. With completion events on (Linux), an arm cuts it short (rdmany_link_arm): the helper
 * waits on the count's word while it is 0, so that the first event of a program that has not armed for a while is
 * not late by up to a period either. */
static void lb_helper_doze(struct lb_ep *t, const struct timespec *nap, int events)
{
#if defined(__linux__)
	if (events) {
		long r;

		__atomic_add_fetch(&lb_g_dozing, 1, __ATOMIC_SEQ_CST);
		r = syscall(SYS_futex, &rdmany_link_armed, FUTEX_WAIT_PRIVATE, 0, nap, NULL, 0);
		__atomic_sub_fetch(&lb_g_dozing, 1, __ATOMIC_SEQ_CST);
		if (r == 0 || errno == EAGAIN) {
			t->hp_woken++;
			atomic_fetch_add_explicit(&lb_g_woken, 1, memory_order_relaxed);
		}
		return;
	}
#endif
	(void)t;
	(void)events;
	nanosleep(nap, NULL);
}

static void *lb_helper(void *arg)
{
	struct lb_ep *t = arg;
	/* a period of a second or more too (a nanosecond field of a billion or more is refused: no sleep at all) */
	struct timespec nap = { (time_t)(t->helper_us / 1000000u), (long)(t->helper_us % 1000000u) * 1000L };
	struct timespec short_nap = { (time_t)(t->event_us / 1000000u), (long)(t->event_us % 1000000u) * 1000L };
	uint32_t seen = atomic_load(&t->calls);
	void (*th)(const char *, unsigned) = rdmany_link_thread_hook;
	int armed = 0, prev_spin = 0, is_short = 0, events = t->event_us && t->event_us < t->helper_us;
	uint32_t pcalls = seen;
	uint64_t act_seen = 0, act_at = 0, pass_at = 0, prev = 0, cpu0 = lb_thread_cpu_ns(), armed_seen = 0;

	if (th)
		th("helper", t->helper_us);     /* the link driver's word on this thread's scheduling (link.h) */

	while (!atomic_load_explicit(&t->helper_stop, memory_order_relaxed)) {
#ifdef RDMANY_TESTING
		lb_test_hold(t);
#endif
		/* a completion queue armed (rdmany_link_armed), or one was within RDMANY_LINK_EVENT_HOLD_MS: short naps, and
		 * the glue's pass at that pace, the progress thread's too (lb_helper_short). The hold: the glue's pass
		 * raises an event and disarms the queue, and its sleeper arms again only once it has read the event */
		int want = 0;
		if (events) {
			if (__atomic_load_n(&rdmany_link_armed, __ATOMIC_RELAXED))
				want = 1, armed_seen = now_ns();
			else if (armed_seen)
				want = now_ns() - armed_seen < t->event_hold_ns;
		}
		unsigned pass_us = want ? t->event_us : t->helper_us;

		if (want != is_short)
			lb_helper_short(t, is_short = want);
		if (armed) {
			uint64_t now = now_ns();
			int spin;
			if (!act_at)
				act_at = now;
			if (now - pass_at >= (uint64_t)pass_us * 1000ull) {
				/* the glue's work keeps the helper's period, whatever this thread's pace */
				pass_at = now;
				lb_helper_mark(t);
				if (lb_pass_hooks(t))
					pcalls = atomic_load_explicit(&t->calls, memory_order_relaxed);
				if (t->r2.mine && lb_trylock(t) == 0) {
					/* stage R2's timers keep the helper's period while it is the progress thread too
					 * (lb_r2_tick), the application calling or not */
					lb_r2_tick(t, now_ns());
					lb_r2_service(t);
					lb_unlock(t);
				}
			}
			spin = now - act_at < t->prog_spin_ns;  /* LB_FOREVER: always */
			/* while the application calls, its own calls serve the peer (lb_progress): this thread keeps off
			 * the lock, which its calls would otherwise find taken */
			uint32_t c = atomic_load_explicit(&t->calls, memory_order_relaxed);
			int back = c != pcalls;
			pcalls = c;
			if (!back && !lb_trylock(t)) {
				if (t->burst && t->burst_len > sizeof(struct rdmany_wire_bhdr))
					lb_flush(t);
				if (!spin)
					t->ka_tick |= 63;       /* after a nap: the keep-alive looks at its clock (lb_keepalive) */
				lb_rx_n(t, LB_PROG_BUDGET);
				lb_rma_serve(t);
				if (spin)
					lb_keepawake(t);
				armed = lb_rma_armed(t);
				lb_unlock(t);
			}
			uint64_t a = atomic_load_explicit(&t->st_activity, memory_order_relaxed);
			if (a != act_seen) {
				act_seen = a;
				act_at = now;
				spin = 1;
			}
			if (prev) {
				/* the time since the last pass is the last pass's: a nap that ends on activity is no spin */
				t->pg_armed_ns += now - prev;
				if (prev_spin)
					t->pg_spin_ns += now - prev;
			}
			prev = now;
			prev_spin = spin;
			if (spin) {
				for (int i = 0; i < 32; i++)
					rdmany_arch_pause();
			} else {
				/* past the spin window (never LB_FOREVER here): naps for prog_naps_ns, then the helper's period (its
				 * short one while a completion queue is armed) */
				int period = now - act_at - t->prog_spin_ns >= t->prog_naps_ns;
				uint64_t ns = period ? (uint64_t)pass_us * 1000ull : t->prog_nap_ns;
#ifdef RDMANY_TESTING
				if (period)
					atomic_fetch_add_explicit(&lb_g_test_prog_period_naps, 1, memory_order_relaxed);
#endif
				struct timespec doze = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
				nanosleep(&doze, NULL);
			}
			if (!armed)
				seen = atomic_load_explicit(&t->calls, memory_order_relaxed);
			continue;
		}
		prev = 0;
		act_at = 0;
		if (is_short)
			nanosleep(&short_nap, NULL);
		else
			lb_helper_doze(t, &nap, events);
		if (is_short) {
			t->hp_naps_short++;
			atomic_fetch_add_explicit(&lb_g_naps_short, 1, memory_order_relaxed);
		} else {
			t->hp_naps++;
			atomic_fetch_add_explicit(&lb_g_naps, 1, memory_order_relaxed);
		}
		/* asked to stop during its nap: no further pass. A pass runs a glue's hooks (rdmany_link_pass_hook), which may
		 * wait for a lock the thread closing this link holds while that thread waits for this one (lb_close) */
		if (atomic_load_explicit(&t->helper_stop, memory_order_relaxed))
			break;
		if (t->rma_on && t->prog_mode != LB_PROG_OFF && !lb_trylock(t)) {
			armed = lb_rma_armed(t);
			lb_unlock(t);
			if (armed) {
				act_seen = atomic_load_explicit(&t->st_activity, memory_order_relaxed);
				continue;
			}
		}
		lb_helper_mark(t);
		uint32_t now = atomic_load_explicit(&t->calls, memory_order_relaxed);
		/* work for an application that is not calling; its calls into the library are this thread's, not the
		 * application's, and must not read as "the application calls" */
		if (lb_pass_hooks(t)) {
			if (now == seen)
				now = seen = atomic_load_explicit(&t->calls, memory_order_relaxed);
		}
		if (t->r2.mine && lb_trylock(t) == 0) {
			/* stage R2's timers, at every pass, the application calling or not (lb_r2_tick) */
			lb_r2_tick(t, now_ns());
			lb_r2_service(t);
			lb_unlock(t);
		}
		if (now != seen) {
			seen = now;
			continue;
		}
		for (int busy = 1; busy && !atomic_load_explicit(&t->helper_stop, memory_order_relaxed);) {
			if (lb_trylock(t))
				break;
			uint64_t before = t->st_rx_frames;
			if (t->burst && t->burst_len > sizeof(struct rdmany_wire_bhdr))
				lb_flush(t);
			/* each pass the keep-alive looks at its clock (lb_keepalive counts 64 calls between looks): with
			 * the helper alone at a period of 16 ms or more, 64 passes outlasted a routed link's time-out
			 * (five keep-alive periods, 1 s), and a quiet peer took this end for lost */
			t->ka_tick |= 63;
			lb_rx(t);
			if (t->rma_on)
				lb_rma_serve(t);
			busy = t->st_rx_frames != before;
			t->st_helper += busy;
			lb_unlock(t);
			if (atomic_load_explicit(&t->calls, memory_order_relaxed) != seen)
				break;
			if (busy)
				lb_helper_mark(t);      /* each round of a stream applied by the helper alone is a pass */
		}
	}
	if (is_short)
		lb_helper_short(t, 0);
	t->pg_cpu_ns = lb_thread_cpu_ns() - cpu0;
	return NULL;
}

/* The helper thread, on its own locked stack when pinning is on (on the system's default stack if that cannot
 * be had). 1 running, 0 not. */
static int lb_helper_start(struct lb_ep *t)
{
	size_t pg = lb_page(), len = pg + LB_HELPER_STACK;
	pthread_attr_t a;
	void *s;

	if (t->pin_on && (s = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) != MAP_FAILED) {
		int ok = 0;
		if (mprotect(s, pg, PROT_NONE) == 0 && pthread_attr_init(&a) == 0) {
			ok = pthread_attr_setstack(&a, (uint8_t *)s + pg, LB_HELPER_STACK) == 0 &&
			     pthread_create(&t->helper, &a, lb_helper, t) == 0;
			pthread_attr_destroy(&a);
		}
		if (ok) {
			/* locked once the thread runs on it: a lock takes the pages wherever the thread is */
			t->stack = s;
			t->stack_len = len;
			t->stack_pin = lb_pin(t, (uint8_t *)s + pg, LB_HELPER_STACK, 0);
			return 1;
		}
		munmap(s, len);
	}
	return pthread_create(&t->helper, NULL, lb_helper, t) == 0;
}

static void lb_wc_copy(struct rdmany_link_ep *ep, void *dst, const void *src, size_t n)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	uint64_t bar = (uint64_t)((uint8_t *)dst - t->fake);
	if (bar < t->window || bar - t->window > t->window - n)
		return;                         /* not in the window of the one peer */
	if (lb_lock(t))
		return;
	lb_write(t, bar - t->window, src, n);
	lb_unlock(t);
}

static void lb_fence(struct rdmany_link_ep *ep)
{
	(void)ep;                               /* the stream keeps the order */
}

static void lb_uc_store(struct rdmany_link_ep *ep, void *dst, const void *v, size_t n)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	uint64_t bar = (uint64_t)((uint8_t *)dst - t->fake);
	if (bar < t->window || bar - t->window > t->window - n)
		return;
	if (lb_lock_at_exit(t))
		return;
	lb_write(t, bar - t->window, v, n);     /* it leaves at the next commit point */
	lb_unlock(t);
}

static void lb_uc_store64(struct rdmany_link_ep *ep, void *dst, uint64_t v)
{
	lb_uc_store(ep, dst, &v, sizeof(v));
}

static void lb_uc_store32(struct rdmany_link_ep *ep, void *dst, uint32_t v)
{
	lb_uc_store(ep, dst, &v, sizeof(v));
}

static int lb_ctl_read32(struct rdmany_link_ep *ep, uint32_t off, uint32_t *val)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int rc = 0;

	*val = 0xFFFFFFFFu;                     /* what a control page that does not answer reads */
	if (lb_lock(t))
		return 0;
	*val = 0;
	if (t->burst && t->burst_len > sizeof(struct rdmany_wire_bhdr))
		lb_flush(t);                    /* a control page access is a commit point */
	lb_rx(t);
	switch (off) {
	case RDMANY_CTL_MAGIC: *val = RDMANY_CTL_MAGIC_VALUE; break;
	case RDMANY_CTL_VERSION: *val = RDMANY_CTL_VERSION_VALUE; break;
	case RDMANY_CTL_PORT: *val = (t->link->port & 0xFF) | ((t->link->cable_id & 0xFF) << 8); break;
	case RDMANY_CTL_GENERATION: *val = t->generation; break;
	case RDMANY_CTL_LAYOUT: *val = t->window_log2 | (1u << 8) | (14u << 16); break;
	case RDMANY_CTL_LINK: *val = (t->link->speed & 0xF) | (4u << 4) | RDMANY_LINK_UP | RDMANY_LINK_CLEAN; break;
	case RDMANY_CTL_EVENTS: *val = t->events; break;
	case RDMANY_CTL_HOST_STATE: *val = t->host_state; break;
	case RDMANY_CTL_SCRATCH: *val = t->scratch; break;
	case RDMANY_CTL_PEER(0, RDMANY_PEER_PORT): *val = t->link->peer_port; break;
	case RDMANY_CTL_PEER(0, RDMANY_PEER_STATE): {
		int mine = (t->rx_ctrl & RDMANY_RX_COMMIT) != 0;
		uint32_t v = t->refusal << 8;
		if (t->established && t->lops->peer_gone && t->lops->peer_gone(t->link)) {
			TBDBG(t, "the peer's process is gone");
			lb_peer_lost(t, "the peer's process is gone");
			lb_peer_reset(t);
			__atomic_store_n(&t->peer_session, 0, __ATOMIC_RELEASE);
			lb_void_header(t);
			lb_quiet(t, "its process is gone");
		}
		if (t->established && !t->dead) {
			v |= RDMANY_PS_PRESENT | RDMANY_PS_LINKS_CLEAN;
			if (t->peer_area_log2)
				v |= RDMANY_PS_PEER_REGISTERED | RDMANY_PS_WINDOW;
			if (mine)
				v |= RDMANY_PS_REVERSE;
		}
		if (mine)
			v |= RDMANY_PS_REGISTERED;
		*val = v;
		break;
	}
	case RDMANY_CTL_PEER(0, RDMANY_PEER_RX_ADDR_LO): *val = (uint32_t)t->rx_addr; break;
	case RDMANY_CTL_PEER(0, RDMANY_PEER_RX_ADDR_HI): *val = (uint32_t)(t->rx_addr >> 32); break;
	case RDMANY_CTL_PEER(0, RDMANY_PEER_RX_CTRL): *val = t->rx_ctrl; break;
	default:
		if (off >= RDMANY_CTL_PEER_BASE + RDMANY_CTL_PEER_STRIDE && off < RDMANY_CTL_PEER_BASE + RDMANY_CTL_PEER_STRIDE * RDMANY_CTL_MAX_SLOTS &&
		    (off - RDMANY_CTL_PEER_BASE) % RDMANY_CTL_PEER_STRIDE == RDMANY_PEER_PORT)
			*val = RDMANY_PEER_NONE;   /* one cable, one peer */
		break;
	}
	lb_unlock(t);
	return rc;
}

static int lb_ctl_write32(struct rdmany_link_ep *ep, uint32_t off, uint32_t val)
{
	struct lb_ep *t = (struct lb_ep *)ep;

	if (lb_lock_at_exit(t))
		return 0;
	switch (off) {
	case RDMANY_CTL_HOST_STATE:
		t->host_state = val & 1;
		if (!(val & 1) && t->rx_ctrl) {
			t->rx_ctrl = 0;
			t->hello_dirty = 1;
			t->events++;
		}
		break;
	case RDMANY_CTL_SCRATCH: t->scratch = val; break;
	case RDMANY_CTL_PEER(0, RDMANY_PEER_RX_ADDR_LO): t->rx_addr = (t->rx_addr & ~0xFFFFFFFFull) | val; break;
	case RDMANY_CTL_PEER(0, RDMANY_PEER_RX_ADDR_HI): t->rx_addr = (t->rx_addr & 0xFFFFFFFFull) | ((uint64_t)val << 32); break;
	case RDMANY_CTL_PEER(0, RDMANY_PEER_RX_CTRL):
		t->refusal = 0;
		if (val & RDMANY_RX_COMMIT) {
			unsigned log2 = val & 0xFF;
			if (log2 < 12 || log2 > t->window_log2)
				t->refusal = RDMANY_REFUSE_SIZE;
			else if (t->rx_addr & ((1ull << log2) - 1))
				t->refusal = RDMANY_REFUSE_ALIGN;
			t->rx_ctrl = t->refusal ? 0 : val;
		} else {
			t->rx_ctrl = 0;
		}
		t->hello_dirty = 1;
		t->events++;
		break;
	default: break;                         /* read-only or absent: ignored */
	}
	if (rdmany_at_exit) {
		/* at exit, the courtesy only: the hello that says what changed, then the stores, each once and without
		 * waiting; nothing received is applied (its hooks take locks of their own) */
		if (t->hello_dirty && lb_send_ctl(t, TBK_HELLO) == 0)
			t->hello_dirty = 0;
		if (t->burst)
			lb_flush(t);
	} else {
		lb_rx(t);                       /* a hello that became due leaves now */
	}
	lb_unlock(t);
	return 0;
}

static void *lb_map_bar(struct rdmany_link_ep *ep, uint64_t off, size_t len)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	if (off > t->fake_len || len > t->fake_len - off)
		return NULL;
	return t->fake + off;                   /* never dereferenced: every store goes through this backend */
}

static void lb_unmap(struct rdmany_link_ep *ep, void *va, size_t len)
{
	(void)ep;
	(void)va;
	(void)len;
}

static int lb_rx_alloc(struct rdmany_link_ep *ep, size_t len, size_t align, uint64_t want_bus, void **va, uint64_t *bus)
{
	struct lb_ep *t = (struct lb_ep *)ep;

	if (t->area)
		return -ENOSPC;                 /* one peer, one area */
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return -ENOMEM;
	uint64_t b = want_bus ? want_bus : LB_BUS_DEFAULT;
	if (align && (b & (align - 1))) {
		munmap(p, len);
		return -EINVAL;
	}
	uint64_t *ok = calloc((len / RDMANY_PAGE_SIZE + 64) / 64, sizeof(uint64_t));   /* nothing allowed yet */
	if (!ok) {
		munmap(p, len);
		return -ENOMEM;
	}
	int pin = lb_pin(t, p, len, 1);         /* the peer's writes land here, from the helper too: page by page */
	int held = lb_lock(t) == 0;
	t->area = p;
	t->area_ok = ok;
	t->area_raw_lo = len;                   /* no raw store anywhere until the transport says where */
	t->area_len = len;
	t->area_bus = b;
	t->area_pin = pin;
	if (held)
		lb_unlock(t);
	*va = p;
	*bus = b;
	return 0;
}

static void lb_rx_free(struct rdmany_link_ep *ep, void *va, size_t len, uint64_t bus)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int pin = LB_PIN_NONE;
	(void)bus;
	int held = lb_lock(t) == 0;
	if (t->area == va) {
		if (t->raw_dst >= t->area && t->raw_dst < t->area + t->area_len) {
			t->raw_dst = NULL;
			if (t->lops->rx_place)
				t->lops->rx_place(t->link, NULL, 0);
		}
		if (t->area_zc > 0)
			lb_zreg(t, 1, t->area + t->area_zc_lo, t->area_len - t->area_zc_lo, 0);
		t->area_zc = 0;
		t->area = NULL;
		free(t->area_ok);
		t->area_ok = NULL;
		pin = t->area_pin;
		t->area_pin = LB_PIN_NONE;
	}
	if (held)
		lb_unlock(t);
	lb_unpin(va, len, pin);
	munmap(va, len);
}

static void lb_rx_allow(struct rdmany_link_ep *ep, void *va, size_t len, int raw)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int held = lb_lock(t) == 0;

	if (t->area && t->area_ok && (uint8_t *)va >= t->area && len && len <= t->area_len &&
	    (size_t)((uint8_t *)va - t->area) <= t->area_len - len) {
		size_t off = (size_t)((uint8_t *)va - t->area);
		for (size_t p = off / RDMANY_PAGE_SIZE; p <= (off + len - 1) / RDMANY_PAGE_SIZE; p++)
			t->area_ok[p / 64] |= 1ull << (p % 64);
		if (raw && off + len == t->area_len && off < t->area_raw_lo)
			t->area_raw_lo = off;   /* a raw part runs to the end of the area (backend.h) */
	}
	if (held)
		lb_unlock(t);
}

static int lb_rx_map_user(struct rdmany_link_ep *ep, void *va, size_t len, uint64_t bus)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int rc = 0;

	int held = lb_lock(t) == 0;
	if (t->nmaps == LB_MAX_MAPS || bus < t->area_bus + t->area_len || bus - t->area_bus > t->window - len)
		rc = -ENOSPC;
	else
		t->maps[t->nmaps++] = (struct lb_map){ bus, len, va, 0 };      /* written only where lb_rx_open opens it */
	if (held)
		lb_unlock(t);
	return rc;
}

static int lb_rx_unmap_user(struct rdmany_link_ep *ep, void *va, size_t len, uint64_t bus)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int rc = -ENOENT;

	(void)len;
	int held = lb_lock(t) == 0;
	for (unsigned i = 0; i < t->nmaps; i++) {
		if (t->maps[i].va == va && t->maps[i].bus == bus) {
			/* the places open in it close (their handles are then ignored); a write under way toward it stops
			 * landing: its remainder is dropped */
			lb_open_drop_range(t, t->maps[i].bus, t->maps[i].len);
			if (t->op_dst >= t->maps[i].va && t->op_dst < t->maps[i].va + t->maps[i].len)
				t->op_dst = NULL;
			if (t->raw_dst >= t->maps[i].va && t->raw_dst < t->maps[i].va + t->maps[i].len) {
				t->raw_dst = NULL;
				if (t->lops->rx_place)
					t->lops->rx_place(t->link, NULL, 0);
			}
			if (t->maps[i].zc > 0)
				lb_zreg(t, 1, t->maps[i].va, t->maps[i].len, 0);
			t->maps[i] = t->maps[--t->nmaps];
			t->map_hint = 0;
			rc = 0;
			break;
		}
	}
	if (held)
		lb_unlock(t);
	return rc;
}

/* The transport is about to offer the peer [bus, bus + len) as the place of a message, for its binding of peer session
 * `session`: the peer may write it from now until lb_rx_close with *handle (see "What a peer may write" at the top).
 * 0; -ESTALE: `session` is not the peer's now (or is 0); -ENOENT: no mapping holds it; -ENOSPC: no room; -EBUSY: this
 * thread holds the lock already (a signal handler that calls the library). On -ESTALE the transport places nothing for
 * that receive; on another error it places the message elsewhere (the bounce arena).
 *
 * The session is checked here, under the lock that lb_rx_hello holds when it takes a new process's hello (lb_peer_reset
 * closes every place, then the session changes): a place is either opened before that hello and closed by it, or
 * refused. Without the check a channel bound to the earlier process, which has not looked since (its next poll or
 * send), opened a place that the new process could write until that look. */
static int lb_rx_open(struct rdmany_link_ep *ep, uint64_t bus, size_t len, uint64_t session, uint64_t *handle)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int rc = -ENOENT;

	*handle = 0;
	if (!len || len > UINT32_MAX)
		return -EINVAL;
	if (lb_lock(t))
		return -EBUSY;
	if (!session || session != t->peer_session) {
		t->st_open_stale++;
		lb_unlock(t);
		return -ESTALE;
	}
	for (unsigned k = 0; k < t->nmaps; k++) {
		unsigned mi = (t->map_hint + k) % t->nmaps;
		const struct lb_map *m = &t->maps[mi];
		if (bus < m->bus || bus - m->bus >= m->len || len > m->len - (bus - m->bus))
			continue;
		uint32_t i = t->open_free;
		if (i)
			t->open_free = t->opens[i - 1].next;
		else if (t->open_top < LB_MAX_OPEN)
			i = ++t->open_top;
		if (!i) {
			rc = -ENOSPC;
			if (!t->st_open_full++)
				TBDBG(t, "%u places of messages open toward the peer already: a receive is bounced instead", t->nopen);
			break;
		}
		struct lb_open *o = &t->opens[i - 1];
		uint32_t c = lb_open_chain(bus);
		o->bus = bus;
		o->va = m->va + (bus - m->bus);
		o->len = (uint32_t)len;
		o->gen++;
		o->next = t->open_chain[c];
		t->open_chain[c] = i;
		t->nopen++;
		t->map_hint = mi;
		*handle = (uint64_t)o->gen << 32 | i;
		rc = 0;
		break;
	}
	lb_unlock(t);
	return rc;
}

/* The place a handle of lb_rx_open names closes: its message arrived, or its receive was flushed, or its channel
 * closed or died. A write under way into it stops landing. A handle whose place is gone already (its mapping went, or
 * the peer's process changed) is ignored. */
static void lb_rx_close(struct rdmany_link_ep *ep, uint64_t handle)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	uint32_t i = (uint32_t)handle;

	if (lb_lock(t))
		return;                         /* a signal handler: the place stays open until its mapping goes */
	if (i && i <= t->open_top && t->opens[i - 1].len && t->opens[i - 1].gen == (uint32_t)(handle >> 32))
		lb_open_drop(t, i);
	lb_unlock(t);
}

/* add: the stores this thread makes until its tx_mark come from [va, va + len), which stays unchanged
 * until tx_done: they may leave straight from it. Else: the region is going away. */
static void lb_mem_note(struct rdmany_link_ep *ep, void *va, size_t len, int add)
{
	struct lb_ep *t = (struct lb_ep *)ep;

	if (!(t->zc & LB_ZC_TX) || !va || !len)
		return;
	if (lb_lock(t))
		return;
	unsigned i = 0;
	while (i < t->nsrcs && (t->srcs[i].va != (uint8_t *)va || t->srcs[i].len != len))
		i++;
	if (add) {
		if (i == t->nsrcs && t->nsrcs < LB_MAX_SRCS)
			t->srcs[t->nsrcs++] = (struct lb_src){ va, len, 0 };
		t->armed_by = (uintptr_t)pthread_self();
		t->arm_mark = 0;
	} else if (i < t->nsrcs) {
		if (t->srcs[i].zc > 0)
			lb_zreg(t, 0, t->srcs[i].va, t->srcs[i].len, 0);
		t->srcs[i] = t->srcs[--t->nsrcs];
	}
	lb_unlock(t);
}

static uint64_t lb_tx_mark(struct rdmany_link_ep *ep)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	uint64_t mark = 0;

	if (!(t->zc & LB_ZC_TX) || lb_lock(t))
		return 0;
	if (t->armed_by == (uintptr_t)pthread_self()) {
		mark = t->arm_mark;
		t->armed_by = 0;
		t->arm_mark = 0;
	}
	lb_unlock(t);
	return mark;
}

static int lb_tx_done(struct rdmany_link_ep *ep, uint64_t mark)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int rc;

	if (lb_lock(t))
		return 0;
	rc = t->lops->tx_done ? t->lops->tx_done(t->link, mark) : 1;
	if (rc != 1 && (t->dead || !t->established))
		rc = -EIO;                      /* what is still queued toward a peer that is gone never leaves */
	lb_unlock(t);
	return rc;
}

/* ---- datagrams (the engine's design notes, section 24) ------------------------------------------------- */

/* One datagram toward the link's peer, as one RDMANY_WIRE_OP_DGRAM operation in the burst under construction: it leaves at
 * the next commit (a poll, or the helper's next pass), or at once when the burst is full. Never waits (backend.h). */
static int lb_dgram_send(struct rdmany_link_ep *ep, const struct rdmany_dgram *h, const struct rdmany_seg *seg, int nseg)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	size_t total = 0;
	int rc;

	for (int i = 0; i < nseg; i++)
		total += seg[i].len;
	if (total > RDMANY_WIRE_DGRAM_MAX)
		return -EMSGSIZE;
	size_t padded = (total + 15) & ~(size_t)15, need = sizeof(struct rdmany_wire_op) + RDMANY_WIRE_DGRAM_HDR + padded;
	if (lb_lock(t))
		return -EAGAIN;                 /* (this thread holds the lock already: never so) */
	if (t->dead)
		rc = -EPIPE;
	else if (!t->established || t->quiet)
		rc = t->was_up ? -ENOTCONN : -EAGAIN;
	else if (!(t->peer_features & RDMANY_WIRE_F_DGRAM) && !LB_UD_ANYWAY(t))
		rc = -EOPNOTSUPP;
	else
		rc = lb_room_try(t, need);
	if (rc == 0) {
		uint8_t *p = t->burst + t->burst_len;
		struct rdmany_wire_op op = { RDMANY_WIRE_OP_DGRAM, (uint32_t)(RDMANY_WIRE_DGRAM_HDR + total), 0 };
		struct rdmany_dgram w = *h;

		w.hops = 0;
		w.rsvd[0] = w.rsvd[1] = 0;
		w.rsvd2 = 0;
		memcpy(p, &op, sizeof(op));
		memcpy(p + sizeof(op), &w, sizeof(w));
		p += sizeof(op) + sizeof(w);
		for (int i = 0; i < nseg; i++) {
			memcpy(p, seg[i].base, seg[i].len);
			p += seg[i].len;
		}
		if (padded != total)
			memset(p, 0, padded - total);
		t->burst_len += need;
		t->st_dg_tx++;
		if (t->burst_cap - t->burst_len < 2 * sizeof(struct rdmany_wire_op))
			lb_flush_try(t);        /* full: it leaves now if it can, else at the next commit */
	}
	lb_unlock(t);
	return rc;
}

static int lb_dgram_state(struct rdmany_link_ep *ep)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int held = lb_lock(t) == 0, st;

	if (t->dead)
		st = RDMANY_DGS_DEAD;
	else if (t->established && !t->quiet)
		st = (t->peer_features & RDMANY_WIRE_F_DGRAM) || LB_UD_ANYWAY(t) ? RDMANY_DGS_UP : RDMANY_DGS_NOT_TAKEN;
	else
		st = t->was_up ? RDMANY_DGS_LEFT : RDMANY_DGS_COMING;
	if (held)
		lb_unlock(t);
	return st;
}

static void lb_r2_close(struct lb_ep *t);
static void lb_counts(struct lb_ep *t, struct rdmany_link_counts *c);
static void lb_r2_release(struct lb_ep *t);

/* The endpoint's own memory, unlocked and given back: the padding frame, the helper's stack (the thread has been
 * joined), stage R2's store, the structure itself. */
static void lb_release(struct lb_ep *t)
{
	size_t len = t->ep_len;
	int pin = t->ep_pin;

	for (unsigned i = 0; i < LB_RQP_PAGES; i++) {
		struct lb_rqp_page *pg = atomic_load_explicit(&t->rq_pages[i], memory_order_relaxed);
		if (pg) {
			lb_unpin(pg, lb_page_round(sizeof(*pg)), pg->pin);
			munmap(pg, lb_page_round(sizeof(*pg)));
		}
	}
	if (t->resp) {
		lb_unpin(t->resp, lb_page_round(t->resp_cap * sizeof(*t->resp)), t->resp_pin);
		munmap(t->resp, lb_page_round(t->resp_cap * sizeof(*t->resp)));
	}

	lb_r2_release(t);
	if (t->area) {                          /* (the transport frees its area before the backend closes) */
		lb_unpin(t->area, t->area_len, t->area_pin);
		t->area_pin = LB_PIN_NONE;
	}
	if (t->pad) {
		lb_unpin(t->pad, t->pad_len, t->pad_pin);
		munmap(t->pad, t->pad_len);
	}
	if (t->stack) {
		lb_unpin((uint8_t *)t->stack + (t->stack_len - LB_HELPER_STACK), LB_HELPER_STACK, t->stack_pin);
		munmap(t->stack, t->stack_len);
	}
	lb_unpin(t, len, pin);
	munmap(t, len);
}

/* Stage R2 at close (lb_close), before the goodbye: every unit sent stays this end's to send again until the peer has
 * acknowledged it. Without this a unit lost on the way out (the burst that told the peer its reliable messages were
 * taken, the last messages of a stream) was never sent again once this process had left: the peer then waited for
 * ever for what it lacked, or found this end's process gone and flushed what it waited on (r2-rc-faults and
 * r2-uc-faults on the Macs). The receive path and the timers run here as the helper would (it has stopped) until
 * nothing sent is unacknowledged, the peer says its own goodbye, is found gone, the link is given up, or
 * LB_R2_DRAIN_NS has passed. The peer acknowledges while still in session, before any goodbye: a position that may
 * not send first sends nothing toward a peer after its goodbye (lb_quiet), so the goodbye itself is not waited for;
 * if it is lost, the peer takes this end for lost rather than closed in order, as under stage R1. Lock held. */
static void lb_r2_drain_on(struct lb_ep *t, uint64_t start)
{
	struct timespec nap = { 0, 20000 };
	uint64_t now;

	while (!t->dead && t->established && lb_r2_on(t)) {
		lb_r2_trim(t);
		if (t->r2.tail == t->tx_fseq)
			return;                         /* the peer has every unit this end sent */
		now = now_ns();
		if (now - start > LB_R2_DRAIN_NS) {
			TBDBG(t, "stage R2 at close: frames from %u still not acknowledged after %llu ms: the goodbye goes as it is",
			      t->r2.tail, (unsigned long long)(LB_R2_DRAIN_NS / 1000000ull));
			return;
		}
		if (t->lops->peer_gone && t->lops->peer_gone(t->link))
			return;
		lb_rx(t);
		lb_r2_tick(t, now);
		lb_r2_service(t);
		nanosleep(&nap, NULL);
	}
}

/* The drain's rounds send LB_R2_DRAIN_UNITS units per pass, and no round waits for room (lb_r2_round): a peer that
 * stops consuming, or frees room just in time for each unit, holds this end's close (and the back end's lock) for
 * LB_R2_DRAIN_NS and a pass, not for a stall per unit (the protection review, N5). Lock held. */
static void lb_r2_drain(struct lb_ep *t)
{
	t->r2.pass_units = LB_R2_DRAIN_UNITS;
	lb_r2_drain_on(t, now_ns());
	t->r2.pass_units = 0;
}

static void lb_close(struct rdmany_link_ep *ep)
{
	struct lb_ep *t = (struct lb_ep *)ep;

	if (t->helper_on) {
		atomic_store(&t->helper_stop, 1);
		pthread_join(t->helper, NULL);
	}
	int held = lb_lock(t) == 0;
	if (t->burst) {
		if (t->burst_len > sizeof(struct rdmany_wire_bhdr))
			lb_flush(t);
		else
			t->lops->tx_put(t->link, t->burst, 0);
		t->burst = NULL;
	}
	if (t->established && lb_r2_on(t)) {
		lb_r2_drain(t);
		t->r2.resend_due = t->r2.resend_cont = 0;      /* what the drain left owed stays so: the goodbye goes */
	}
	if (t->established) {
		lb_send_ctl(t, TBK_BYE);
	} else {
		/* Toward no established peer: the frames of this end still waiting in the link are what its lane is
		 * released with (on Linux the kernel then parks it with them, and an AMD router's next adoption cannot
		 * restart its transmit ring over them). A reading, for the statistics: it counts as one taken while not
		 * established (tx_pending_max). */
		uint64_t left;
		uint32_t pending;
		if (lb_tx_reading(t, &left, &pending) == 0) {
			t->st_close_pending = pending;
			t->st_close_looked = 1;
		}
	}
	TBDBG(t, "closing: %llu bursts, %llu frames sent, %llu frames received, %llu hello/ack frames, %llu waits for room, "
	      "%llu writes outside the registered memory (%llu of them into caller memory where no receive was open to the "
	      "peer, %llu into pages of the receive area not allowed to it), %llu frames dropped before the hello exchange, "
	      "%llu passes of the helper thread with frames; the helper's longest "
	      "time between two passes %llu us, %llu passes later than 100 ms, %llu later than 1 s; memory locked for it "
	      "%llu of %llu bytes asked%s",
	      (unsigned long long)t->st_bursts, (unsigned long long)t->st_tx_frames,
	      (unsigned long long)t->st_rx_frames, (unsigned long long)t->st_ctl, (unsigned long long)t->st_waits,
	      (unsigned long long)t->st_stray, (unsigned long long)t->st_stray_shut, (unsigned long long)t->st_stray_page,
	      (unsigned long long)t->st_prehello, (unsigned long long)t->st_helper,
	      (unsigned long long)(t->hp_max_gap / 1000),
	      (unsigned long long)t->hp_late, (unsigned long long)t->hp_very_late, (unsigned long long)t->st_pin_locked,
	      (unsigned long long)t->st_pin_asked, t->pin_on ? "" : " (RDMANY_LINK_HELPER_PIN=0)");
	if (t->hp_naps || t->hp_naps_short)
		TBDBG(t, "the helper's wake-ups: %llu after naps of %u us (%llu of them cut short by an arm); %llu after short "
		      "naps of %u us while a completion queue was armed or had been within %llu ms, over %.3f s (%.0f a second)",
		      (unsigned long long)t->hp_naps, t->helper_us, (unsigned long long)t->hp_woken,
		      (unsigned long long)t->hp_naps_short, t->event_us, (unsigned long long)(t->event_hold_ns / 1000000),
		      (double)t->hp_short_ns / 1e9, t->hp_short_ns ? (double)t->hp_naps_short * 1e9 / (double)t->hp_short_ns : 0.0);
	if (t->st_silent)
		TBDBG(t, "peers taken for lost after the keep-alive's silence, the link kept: %llu",
		      (unsigned long long)t->st_silent);
	if (t->st_open_scan || t->st_open_full || t->st_open_stale || t->nopen)
		TBDBG(t, "places of messages: %u still open at close, %llu writes found theirs only by a look at all of them, "
		      "%llu receives bounced for want of room, %llu refused to a binding of an earlier process of the peer's",
		      t->nopen, (unsigned long long)t->st_open_scan, (unsigned long long)t->st_open_full,
		      (unsigned long long)t->st_open_stale);
	if (t->st_pending_max)
		TBDBG(t, "the most frames of this end seen waiting in the link while not established or at a keep-alive "
		      "look: %u", t->st_pending_max);
	if (t->st_close_looked)
		TBDBG(t, "frames of this end still waiting in the link at close, toward no established peer: %u",
		      t->st_close_pending);
	if (t->kw_period_ns)
		TBDBG(t, "path kept awake: %llu frames sent for that alone (one per %llu us without another); %llu looks "
		      "found the owner not polling and sent nothing", (unsigned long long)t->st_kw,
		      (unsigned long long)(t->kw_period_ns / 1000), (unsigned long long)t->st_kw_idle);
	if (t->warm_bps)
		TBDBG(t, "path kept warm at %llu MB/s: %llu whole frames of nothing sent, beside %llu bytes of its own",
		      (unsigned long long)(t->warm_bps / 1000000), (unsigned long long)t->st_warm, (unsigned long long)t->st_tx_bytes);
	if (t->st_dg_tx || t->st_dg_rx || t->st_dg_bad || t->st_gidann || t->st_dg_off)
		TBDBG(t, "datagrams: %llu sent, %llu received, %llu malformed dropped, %llu dropped as this end takes none; "
		      "%llu GID announcements received", (unsigned long long)t->st_dg_tx, (unsigned long long)t->st_dg_rx,
		      (unsigned long long)t->st_dg_bad, (unsigned long long)t->st_dg_off, (unsigned long long)t->st_gidann);
	if (t->st_raw_ops || t->st_raw_rx_ops)
		TBDBG(t, "raw operations: %llu sent (%llu bytes straight from caller memory, %llu copied), %llu received "
		      "(%llu bytes straight into place, %llu copied)", (unsigned long long)t->st_raw_ops,
		      (unsigned long long)t->st_raw_tx_direct, (unsigned long long)t->st_raw_tx_copy,
		      (unsigned long long)t->st_raw_rx_ops, (unsigned long long)t->st_raw_rx_direct,
		      (unsigned long long)t->st_raw_rx_copy);
	char spin_s[24], naps_s[24];
	if (t->st_rma_req || t->st_rma_refused || t->st_rma_dropped || t->st_rma_resp || t->pg_armed_ns)
		TBDBG(t, "one-sided: %llu requests applied (%llu of them atomics), %llu refused, %llu dropped (of an earlier "
		      "session, or after a refusal), %llu answers sent (%llu bytes of read data and atomic results); the progress "
		      "thread armed %llu ms, spinning %llu ms, its processor time %llu ms (RDMANY_RMA_PROGRESS %s, "
		      "RDMANY_RMA_SPIN_US %s, RDMANY_RMA_NAP_US %llu, RDMANY_RMA_NAP_MS %s)",
		      (unsigned long long)t->st_rma_req, (unsigned long long)t->st_rma_atomic,
		      (unsigned long long)t->st_rma_refused, (unsigned long long)t->st_rma_dropped,
		      (unsigned long long)t->st_rma_resp, (unsigned long long)t->st_rma_served,
		      (unsigned long long)(t->pg_armed_ns / 1000000), (unsigned long long)(t->pg_spin_ns / 1000000),
		      (unsigned long long)(t->pg_cpu_ns / 1000000),
		      t->prog_mode == LB_PROG_SPIN ? "spin" : t->prog_mode == LB_PROG_OFF ? "off" : "adaptive",
		      lb_span_str(spin_s, sizeof(spin_s), t->prog_spin_ns, 1000ull),
		      (unsigned long long)(t->prog_nap_ns / 1000ull), lb_span_str(naps_s, sizeof(naps_s), t->prog_naps_ns, 1000000ull));
	atomic_fetch_add_explicit(&lb_g_prog_armed_ns, t->pg_armed_ns, memory_order_relaxed);
	atomic_fetch_add_explicit(&lb_g_prog_spin_ns, t->pg_spin_ns, memory_order_relaxed);
	atomic_fetch_add_explicit(&lb_g_prog_cpu_ns, t->pg_cpu_ns, memory_order_relaxed);
	lb_r2_close(t);
	if (t->close_counts)
		lb_counts(t, t->close_counts);  /* close_counts: all this end sent, the goodbye aside */
	if (held)
		lb_unlock(t);
	t->lops->close(t->link);
	if (t->fake)
		munmap(t->fake, t->fake_len);
	for (unsigned i = 0; i < t->rk_cap; i++)
		free(t->rk_tab[i]);
	free(t->rk_tab);
	lb_release(t);
}

static uint64_t lb_session(void)
{
	uint64_t s = 0;
	FILE *f = fopen("/dev/urandom", "r");
	if (f) {
		if (fread(&s, sizeof(s), 1, f) != 1)
			s = 0;
		fclose(f);
	}
	if (!s)
		s = now_ns() ^ ((uint64_t)getpid() << 32) ^ 0x9E3779B97F4A7C15ull;
	return s ? s : 1;
}

/* Stage R2's settings and memory: the store, the unit being gathered, the burst set aside, all on pages of their own
 * (locked page by page as touched, for the helper, like the receive area). Not asked for (RDMANY_LINK_R2=0; unset, by
 * link: LB_R2_DEFAULT, and not on a link with RDMANY_LINK_CAP_R2_COSTS), without the memory, over a link that cannot carry it,
 * or with zero copy on, this end does not announce it, and r->why_not says why. Asked for (RDMANY_LINK_R2=1) and not
 * possible here: a line says so. */
static void lb_r2_open(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;
	const char *v;
	uint64_t frames = (v = getenv("RDMANY_LINK_R2_FRAMES")) && *v ? strtoull(v, NULL, 0) : LB_R2_FRAMES;
	uint64_t ms = (v = getenv("RDMANY_LINK_R2_RTO_MS")) && *v ? strtoull(v, NULL, 0) : LB_R2_RTO_MS;
	int forced = (v = getenv("RDMANY_LINK_R2")) && *v ? (strtoul(v, NULL, 0) != 0 ? 1 : -1) : 0;
	int on = forced ? forced > 0 : LB_R2_DEFAULT && !(t->link->caps & RDMANY_LINK_CAP_R2_COSTS);
	size_t len;
	uint8_t *p;

	r->retries = (v = getenv("RDMANY_LINK_R2_RETRIES")) && *v ? (uint32_t)strtoul(v, NULL, 0) : LB_R2_RETRIES;
	r->nocheck = (v = getenv("RDMANY_LINK_R2_NOCHECK")) && *v && strtoul(v, NULL, 0) != 0;
	r->rto0_ns = r->rto_ns = (ms ? ms : 1) * 1000000ull;
	if (frames < 64)
		frames = 64;
	if (frames > 4096)
		frames = 4096;
	r->frames = (uint32_t)frames;
	r->forced = forced;
	r->why_not = forced < 0 ? "RDMANY_LINK_R2=0 is set here" :
		     !on ? "this kind of link has it off by default: a join of cables, or Apple's Thunderbolt 5 link" :
		     !(t->link->caps & RDMANY_LINK_CAP_R2) ? "the link does not report damaged frames" :
		     t->zc ? "zero copy is on (RDMANY_LINK_ZC)" : NULL;
	if (forced > 0 && r->why_not)
		lb_r2_line("rdmany: tb %s: RDMANY_LINK_R2=1 is set here, but this link cannot send frames again (%s): "
			"nothing is sent again on it\n", t->link->spec, r->why_not);
	if (r->why_not)
		return;
	len = lb_whole_pages((size_t)r->frames * RDMANY_LINK_FRAME + 2 * RDMANY_LINK_BURST_MAX + (size_t)r->frames * (sizeof(uint32_t) + sizeof(uint64_t)));
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) {
		r->why_not = "no memory for the frames kept for a resend";
		if (forced > 0)
			lb_r2_line("rdmany: tb %s: RDMANY_LINK_R2=1 is set here, but this link cannot send frames again "
				"(%s): nothing is sent again on it\n", t->link->spec, r->why_not);
		return;
	}
	r->store = p;
	r->stage = p + (size_t)r->frames * RDMANY_LINK_FRAME;
	r->park = r->stage + RDMANY_LINK_BURST_MAX;
	r->owners = (uint64_t *)(void *)(r->park + RDMANY_LINK_BURST_MAX);      /* (8-byte aligned: RDMANY_LINK_BURST_MAX is) */
	r->ulen = (uint32_t *)(void *)(r->owners + r->frames);
	r->store_len = len;
	r->store_pin = lb_pin(t, p, len, 1);
	r->tail = t->tx_fseq;
	r->mine = 1;
}

/* The closing statistics of stage R2, and its memory given back. */
static void lb_r2_close(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;

	if (r->st_damaged || r->st_losses || r->st_rounds || r->st_naks_in || r->st_dups)
		TBDBG(t, "stage R2%s: %llu frames came damaged, %llu losses asked to be made good (%llu requests sent, %llu "
		      "checks failed, %llu units taken twice and let pass, %llu returns to order); %llu requests of the peer, "
		      "%llu rounds sent again (%llu frames; %llu of the rounds alone toward a silent peer, %llu frames; %llu "
		      "rounds cut short by the budget or the AMD cap, %llu requests held to one round per time-out); %llu "
		      "losses made good",
		      r->mine ? "" : " (not announced)", (unsigned long long)r->st_damaged, (unsigned long long)r->st_losses,
		      (unsigned long long)r->st_naks_out, (unsigned long long)r->st_badsum, (unsigned long long)r->st_dups,
		      (unsigned long long)r->st_resyncs, (unsigned long long)r->st_naks_in, (unsigned long long)r->st_rounds,
		      (unsigned long long)r->st_resent, (unsigned long long)r->st_probes,
		      (unsigned long long)t->st_probe_frames, (unsigned long long)r->st_cut, (unsigned long long)r->st_held,
		      (unsigned long long)t->st_recovered);
}

/*
 * close_counts (backend.h): the frames sent in sequence, each once (st_tx_frames: under stage R2 every
 * one of them is a unit's, kept for a resend; there is no raw operation then), and those sent again for a loss toward
 * a live peer (st_resent less the probes' frames), and the losses made good (st_recovered, counted where a loss ends).
 * The first two already move where the frames go, the third only at the end of a loss: nothing is added on the data
 * path. Lock held.
 */
static void lb_counts(struct lb_ep *t, struct rdmany_link_counts *c)
{
	c->sent = t->st_tx_frames;
	c->resent = t->r2.st_resent - t->st_probe_frames;
	c->losses = t->st_recovered;
}

/* lb_close writes them there at its end; read by the closing thread only (no lock) */
static void lb_close_counts(struct rdmany_link_ep *ep, struct rdmany_link_counts *c)
{
	struct lb_ep *t = (struct lb_ep *)ep;

	t->close_counts = c;
}

static void lb_r2_release(struct lb_ep *t)
{
	struct lb_r2 *r = &t->r2;

	if (!r->store)
		return;
	lb_unpin(r->store, r->store_len, r->store_pin);
	munmap(r->store, r->store_len);
	r->store = NULL;
}

static uint32_t lb_link_over(struct rdmany_link_ep *ep, unsigned retries, unsigned owner)
{
	struct lb_ep *t = (struct lb_ep *)ep;

	if (retries > 7)
		retries = 7;
	if (owner)
		return atomic_load_explicit(&t->r2.over_own[owner % LB_R2_OWNERS][retries], memory_order_relaxed);
	return atomic_load_explicit(&t->r2.over[retries], memory_order_relaxed);
}

#ifdef RDMANY_TESTING
/* RDMANY_TEST_TB_MUTE=1 (the suite's builds only): this end's links send nothing, ever. Every frame the back end
 * hands its link (hellos, acknowledgements, bursts, a goodbye) is taken as sent and dropped, the burst's space given
 * back; what arrives is taken as usual. Its peer never hears it: a peer that claimed its lanes and never spoke, as a
 * client killed between its claim and its first word is (test_verbs.c, peer-mute-recv). A layered link's own frames
 * (a stripe's probes on its lanes) still leave: they are no word of the back end's. The link's own operations are
 * called through the link (l->ops), never through these copies. */
static int lb_mute_tx_put(struct rdmany_link_end *l, uint8_t *burst, size_t len)
{
	int rc = l->ops->tx_put(l, burst, 0);

	return len ? 0 : rc;
}

static int lb_mute_tx_ctl(struct rdmany_link_end *l, const void *data, size_t len)
{
	(void)l;
	(void)data;
	(void)len;
	return 0;
}

static const struct rdmany_link_ops *lb_test_mute(const struct rdmany_link_ops *real)
{
	static struct rdmany_link_ops copy[4];
	static const struct rdmany_link_ops *of[4];
	static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
	const char *v = getenv("RDMANY_TEST_TB_MUTE");
	const struct rdmany_link_ops *out = real;

	if (!v || !atoi(v))
		return real;
	pthread_mutex_lock(&mu);
	for (int i = 0; i < 4; i++) {
		if (!of[i]) {
			copy[i] = *real;
			copy[i].tx_put = lb_mute_tx_put;
			copy[i].tx_ctl = lb_mute_tx_ctl;
			of[i] = real;
		}
		if (of[i] == real) {
			out = &copy[i];
			break;
		}
	}
	pthread_mutex_unlock(&mu);
	if (out != real)
		fprintf(stderr, "rdmany: tb: RDMANY_TEST_TB_MUTE=1: this end's links send nothing (the suite's mute peer)\n");
	return out;
}
#endif

static int lb_open_on(const struct rdmany_link_ops *lops, const struct rdmany_backend_ops *bops, const char *spec,
		      struct rdmany_link_ep **out)
{
	const char *v = getenv("RDMANY_LINK_HELPER_PIN");
	int pin_on = !(v && *v && !strtoul(v, NULL, 0));
	size_t len = lb_whole_pages(sizeof(struct lb_ep));
	/* on pages of its own (see lb_pages), zeroed by the system */
	struct lb_ep *t = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int rc;

	if (t == MAP_FAILED)
		return -ENOMEM;
	t->ep_len = len;
	t->pin_on = pin_on;
	t->ep_pin = lb_pin(t, t, len, 0);
	t->lops = lops;
	atomic_flag_clear(&t->lock);
	t->verbose = (v = getenv("RDMANY_DEBUG")) && atoi(v);
	if ((rc = lops->open(spec, &t->link))) {
		lb_release(t);
		return rc;
	}
	/* a layered driver may hand out a lower driver's link when it has nothing to add (link_stripe.c with
	 * one lane): the link's own operations are the ones to call */
	t->lops = t->link->ops;
#ifdef RDMANY_TESTING
	t->lops = lb_test_mute(t->lops);
#endif
	t->kw_period_ns = (uint64_t)t->link->keep_frame_us * 1000ull;
	if (t->link->keep_warm_mbps && (t->pad = lb_pages(t, lb_whole_pages(RDMANY_LINK_FRAME), &t->pad_pin))) {
		t->pad_len = lb_whole_pages(RDMANY_LINK_FRAME);
		t->warm_bps = (uint64_t)t->link->keep_warm_mbps * 1000000ull;
	}
	/* The window is offset space, not memory: 1 GiB holds a table of 2^16 slots (the system's queue pair numbers
	 * have 16-bit indices: 128 MiB), the bounce arena and direct placement; only what a peer writes is touched */
	t->window_log2 = (v = getenv("RDMANY_LINK_WINDOW_LOG2")) && *v ? (unsigned)strtoul(v, NULL, 0) : 30;
	if (t->window_log2 < 18 || t->window_log2 > 31)
		t->window_log2 = 30;
	t->window = 1ull << t->window_log2;
	t->force_window = (v = getenv("RDMANY_LINK_PEER_WINDOW")) && *v ? (uint32_t)strtoul(v, NULL, 0) : 0;
	t->stall_ns = ((v = getenv("RDMANY_LINK_STALL_MS")) && *v ? strtoull(v, NULL, 0) : 30000ull) * 1000000ull;
	t->ordered = (v = getenv("RDMANY_LINK_ORDERED")) && *v && atoi(v) != 0;
#ifdef RDMANY_TESTING
	t->win_keep = (v = getenv("RDMANY_TEST_WIN_KEEP_PEER")) && *v && atoi(v) != 0;
	t->win_anywhere = (v = getenv("RDMANY_TEST_WIN_ANYWHERE")) && *v && atoi(v) != 0;
	t->drop_answers = (v = getenv("RDMANY_TEST_RMA_DROP_ANSWERS")) && *v && atoi(v) != 0;
	t->delay_reads_ns = ((v = getenv("RDMANY_TEST_RMA_DELAY_READS_MS")) && *v ? strtoull(v, NULL, 0) : 0) * 1000000ull;
	t->rseq_start = (v = getenv("RDMANY_TEST_RSEQ_START")) && *v ? strtoull(v, NULL, 0) : 0;
	t->cut_at = (v = getenv("RDMANY_TEST_RMA_CUT_AT")) && *v ? strtoull(v, NULL, 0) : 0;
#endif
	t->zc = (v = getenv("RDMANY_LINK_ZC")) && *v ? (unsigned)strtoul(v, NULL, 0) & 7 : 0;
	t->zc_min = (v = getenv("RDMANY_LINK_ZC_MIN")) && *v ? (size_t)strtoull(v, NULL, 0) : 32768;
	t->hello_fast_max = LB_HELLO_FAST;
#ifdef RDMANY_TESTING
	/* the suite's build only: RDMANY_TEST_TB_HELLO_FAST=<n> fast hellos instead (0: the second from the start, as
	 * before; a large number: without bound) */
	if ((v = getenv("RDMANY_TEST_TB_HELLO_FAST")) && *v)
		t->hello_fast_max = (unsigned)strtoul(v, NULL, 0);
#endif
	t->ka_period_ns = ((v = getenv("RDMANY_LINK_KEEPALIVE_MS")) && *v ? strtoull(v, NULL, 0) : 200ull) * 1000000ull;
	t->ka_timeout_ns = 5 * t->ka_period_ns;
	{
		uint64_t ms = (v = getenv("RDMANY_LINK_KEEPALIVE_TIMEOUT_MS")) && *v ? strtoull(v, NULL, 0)
										 : rdmany_link_keepalive_timeout_default_ms;
		if (ms)
			t->ka_timeout_ns = ms * 1000000ull;
		if (t->ka_timeout_ns < 2 * t->ka_period_ns)     /* never on one missed frame */
			t->ka_timeout_ns = 2 * t->ka_period_ns;
	}
	/* the link is told this bound (link.h, peer_silence_ns): a driver that decides by itself when a far end is
	 * gone uses the same one */
	t->link->peer_silence_ns = t->ka_timeout_ns;
	/* on a link whose path can break while both ends live, and on any link if asked: it is also what
	 * tells an end that its peer ended without a word (lb_silence) */
	t->ka_on = t->ka_period_ns && ((t->link->caps & RDMANY_LINK_CAP_KEEPALIVE) ||
				       ((v = getenv("RDMANY_LINK_KEEPALIVE_DIRECT")) && *v ? atoi(v) != 0
											    : rdmany_link_keepalive_direct_default != 0));
	if (t->zc_min < 2 * RDMANY_LINK_FRAME)
		t->zc_min = 2 * RDMANY_LINK_FRAME;
	lb_r2_open(t);
	t->fake_len = (size_t)(2 * t->window);
	t->fake = mmap(NULL, t->fake_len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (t->fake == MAP_FAILED) {
		t->fake = NULL;
		lops->close(t->link);
		lb_release(t);
		return -ENOMEM;
	}
	t->session = lb_session();
	t->generation = (uint32_t)(t->session >> 32) | 1;
	t->ack_thresh = t->link->rx_window / 4 ? t->link->rx_window / 4 : 1;
	t->ep.ops = bops;
	snprintf(t->ep.info.spec, sizeof(t->ep.info.spec), "%s", t->link->spec);
	t->ep.info.bar_size = 2 * t->window;
	t->ep.info.dma_page = 4096;     /* nothing is mapped for a device: caller memory is written by this process */
	t->dgram_on = !((v = getenv("RDMANY_UD")) && *v && !atoi(v));
#ifdef RDMANY_TESTING
	t->dgram_anyway = (v = getenv("RDMANY_TEST_UD_ANYWAY")) && *v && atoi(v);
#endif
	t->ep.info.caps = RDMANY_CAP_CHOOSE_BUS | RDMANY_CAP_MAP_USER | RDMANY_CAP_OWN_STORES | RDMANY_CAP_PROGRESS |
			  (t->dgram_on ? RDMANY_CAP_DGRAM : 0);
	/* one-sided operations (RDMANY_RMA=0: neither announced nor served), and the progress thread's pace */
	t->rma_on = !((v = getenv("RDMANY_RMA")) && *v && !strtoul(v, NULL, 0));
	if (t->rma_on)
		t->ep.info.caps |= RDMANY_CAP_RMA;
	t->atomic_on = t->rma_on && !((v = getenv("RDMANY_ATOMIC")) && *v && !strtoul(v, NULL, 0));
	if (t->atomic_on)
		t->ep.info.caps |= RDMANY_CAP_ATOMIC;
	v = getenv("RDMANY_RMA_PROGRESS");
	t->prog_mode = v && !strcmp(v, "spin") ? LB_PROG_SPIN : v && !strcmp(v, "off") ? LB_PROG_OFF : LB_PROG_ADAPTIVE;
	if (v && *v && strcmp(v, "spin") && strcmp(v, "off") && strcmp(v, "adaptive"))
		fprintf(stderr, "rdmany: RDMANY_RMA_PROGRESS=%s is not adaptive, spin or off: adaptive is used\n", v);
	t->prog_spin_ns = lb_env_span_ns("RDMANY_RMA_SPIN_US", LB_PROG_SPIN_US, 1000ull, UINT64_MAX, 1);
	if (t->prog_mode == LB_PROG_SPIN)
		t->prog_spin_ns = LB_FOREVER;
	t->prog_nap_ns = lb_env_span_ns("RDMANY_RMA_NAP_US", LB_PROG_NAP_US, 1000ull, LB_PROG_NAP_MAX_US, 0);
	/* naps for ever unless RDMANY_RMA_NAP_MS says how long (the user's choice for 0.2: a target that may be written to
	 * answers the first write after a quiet spell within a nap; battery life is not the concern of such a host) */
	v = getenv("RDMANY_RMA_NAP_MS");
	t->prog_naps_ns = v && *v ? lb_env_span_ns("RDMANY_RMA_NAP_MS", LB_PROG_NAPS_MS, 1000000ull, UINT64_MAX, 1) :
		LB_FOREVER;
	TBDBG(t, "link %s (%s): port %u, peer port %u, cable %u, receive window %u frames, session %016llx, zero copy 0x%x "
	      "(link capabilities 0x%x)", t->link->spec, lops->name, t->link->port, t->link->peer_port, t->link->cable_id,
	      t->link->rx_window, (unsigned long long)t->session, t->zc, t->link->caps);
	int held = lb_lock(t) == 0;
	lb_rx(t);                               /* the first hello */
	if (held)
		lb_unlock(t);
	t->helper_us = (v = getenv("RDMANY_TB_HELPER_US")) && *v ? (unsigned)strtoul(v, NULL, 0) : 1000;
	t->event_us = (v = getenv("RDMANY_LINK_EVENT_US")) && *v ? (unsigned)strtoul(v, NULL, 0) : 50;
	t->event_hold_ns = ((v = getenv("RDMANY_LINK_EVENT_HOLD_MS")) && *v ? strtoull(v, NULL, 0) : 10) * 1000000ull;
	if (t->helper_us && lb_helper_start(t))
		t->helper_on = 1;
	if (t->rma_on && !t->helper_on)
		TBDBG(t, "no helper thread (RDMANY_TB_HELPER_US=0): a peer's one-sided writes land only while this process "
		      "calls the library");
	*out = &t->ep;
	return 0;
}

#define LB_BACKEND(NAME, STR, LOPS) \
	static int NAME##_enumerate(char specs[][RDMANY_SPEC_MAX], int max) { return (LOPS).enumerate(specs, max); } \
	static int NAME##_open(const char *spec, struct rdmany_link_ep **out); \
	const struct rdmany_backend_ops NAME = { \
		.name = STR, .enumerate = NAME##_enumerate, .open = NAME##_open, .close = lb_close, \
		.ctl_read32 = lb_ctl_read32, .ctl_write32 = lb_ctl_write32, \
		.map_uc = lb_map_bar, .map_wc = lb_map_bar, .unmap = lb_unmap, \
		.rx_alloc = lb_rx_alloc, .rx_free = lb_rx_free, .rx_map_user = lb_rx_map_user, .rx_unmap_user = lb_rx_unmap_user, \
		.rx_open = lb_rx_open, .rx_close = lb_rx_close, .rx_allow = lb_rx_allow, .rx_clears = lb_rx_clears, \
		.wc_copy = lb_wc_copy, .fence = lb_fence, .uc_store64 = lb_uc_store64, .uc_store32 = lb_uc_store32, \
		.progress = lb_progress, .mem_note = lb_mem_note, .tx_mark = lb_tx_mark, .tx_done = lb_tx_done, \
		.rma = &lb_rma_ops, \
		.dgram_send = lb_dgram_send, .dgram_state = lb_dgram_state, \
		.link_over = lb_link_over, .helped = lb_helped, .close_counts = lb_close_counts, \
	}; \
	static int NAME##_open(const char *spec, struct rdmany_link_ep **out) \
	{ \
		return lb_open_on(&(LOPS), &NAME, spec, out); \
	}

LB_BACKEND(rdmany_backend_sim, "sim", rdmany_link_sim)
LB_BACKEND(rdmany_backend_sim_route, "sim-route", rdmany_link_route_sim)
LB_BACKEND(rdmany_backend_sim_lanes, "sim-lanes", rdmany_link_stripe_sim)
/* a queue pair connected to another of its own device (verbs_front.c: a device's loop node; link_loop.c) */
LB_BACKEND(rdmany_backend_tbloop, "tbloop", rdmany_link_loop)
#ifdef RDMANY_UC
/* frames over unreliable connected queue pairs of a device that is not ours (tblink_uc.c): a simulated one, and a
 * verbs device (Apple's RDMA over Thunderbolt 5 on macOS). In the builds that carry that link (rdmany/engine/Makefile,
 * rdma-core/macos/build-provider.sh); the others (the Linux provider, the Linux link's suite) need none of its files */
LB_BACKEND(rdmany_backend_tbucsim, "tbucsim", rdmany_link_uc_sim)
LB_BACKEND(rdmany_backend_tbuc, "tbuc", rdmany_link_uc)
#endif
#ifdef __linux__
LB_BACKEND(rdmany_backend_tb, "tb", rdmany_link_tb_linux)
LB_BACKEND(rdmany_backend_tb_route, "tb-route", rdmany_link_route_tb_linux)
LB_BACKEND(rdmany_backend_tb_lanes, "tb-lanes", rdmany_link_stripe_tb_linux)
#endif
#ifdef __APPLE__
LB_BACKEND(rdmany_backend_tb, "tb", rdmany_link_tb_macos)
LB_BACKEND(rdmany_backend_tb_route, "tb-route", rdmany_link_route_tb_macos)
LB_BACKEND(rdmany_backend_tb_lanes, "tb-lanes", rdmany_link_stripe_tb_macos)
#endif
