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
 * and the transport fails its queue pairs).
 * Departure: on a link whose position may not send first (link.h,
 * RDMANY_LINK_CAP_NO_SEND_FIRST: an AMD host router's), nothing is sent toward a peer
 * after its BYE, or once it is taken for lost, until a hello is heard: the
 * peer's next process speaks first (lb_quiet, lb_rx).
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
 * transport's rings and its bounce arena: that peer's own channels only), and
 * in caller memory mapped for direct placement only inside the place of a
 * message open now: from the transport's credit of direct placement for it
 * (lb_rx_open, before the credit leaves) until that receive is done (the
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
 *   RDMANY_BACKEND=tb         macOS: the TBDirect kernel extension (tb_link_macos.c)
 *   RDMANY_BACKEND=sim-route     several hosts on simulated cables, a peer per (cable, host),
 *   RDMANY_BACKEND=tb-route        relayed by the hosts in between (link_route.c over the
 *                              simulated link, and over the kernel extension on macOS)
 *   RDMANY_LINK_KEEPALIVE_MS    keep-alive period on links that ask for one (routed
 *                              links; default 200; 0: none). The peer is taken for
 *                              lost after five periods without a frame from it, or
 *                              after RDMANY_LINK_KEEPALIVE_TIMEOUT_MS if set; the
 *                              link is kept for whoever answers next (lb_silence)
 *   RDMANY_LINK_KEEPALIVE_DIRECT  1: keep-alive on every link, not only routed ones
 *   RDMANY_LINK_WINDOW_LOG2     window size (default 25: 32 MiB)
 *   RDMANY_LINK_STALL_MS        a sender gives the link up after this long
 *                              without room (default 30000; 0: never)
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
 *                              comes next (the behaviour of 0.1), so that the suite
 *                              sees its scenarios fail
 *   RDMANY_TEST_WIN_ANYWHERE  the same, 1: a write into caller memory mapped for
 *                              receives lands anywhere in the mapping (0.1's rule)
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
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "rdmany/backend.h"
#include "rdmany/ctlpage.h"
#include "rdmany/glue.h"
#include "rdmany/link.h"
#include "rdmany/wire.h"
#include "rdmany/transport.h"          /* the header the transport keeps at the start of the area (lb_void_header) */

#define LB_RESERVE      8u               /* frames of the peer's window kept for hello and acknowledgement frames */
#define LB_HELLO_NS     20000000ull      /* hello period until the peer answers */
#define LB_HELLO_BLIND_NS 1000000000ull  /* the same, unasked, on a link that cannot say whether the last hello left (lb_rx) */
#define LB_RX_BUDGET    2048             /* frames applied per call */
#define LB_MAX_MAPS     256
#define LB_MAX_OPEN     1024u            /* places of messages open at once: the transport's 7 channels of 124 credits */
#define LB_OPEN_CHAINS  2048u            /* chains of open places by their first byte (lb_open_chain: 11 bits) */
#define LB_BUS_DEFAULT  0x8000000000ull

#define LB_HELPER_STACK (256u * 1024u)   /* the helper's own stack (its deepest path, a lost link's messages, needs a
					  * few tens of KiB) */
#define LB_LATE_NS      100000000ull     /* a pass of the helper later than this after the one before is late */
#define LB_VERY_LATE_NS 1000000000ull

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

struct lb_ep {
	struct rdmany_ep ep;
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
	struct lb_map maps[LB_MAX_MAPS];
	unsigned nmaps, map_hint;
	int area_zc;
	uint32_t open_free, open_top, open_hint, nopen;  /* the places of messages open: opens[], at the end */
#ifdef RDMANY_TESTING
	int win_keep;                   /* RDMANY_TEST_WIN_KEEP_PEER=1 */
	int win_anywhere;               /* RDMANY_TEST_WIN_ANYWHERE=1 */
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
	uint64_t session, peer_session;
	int established;
	int dead;
	uint32_t peer_area_log2, peer_window, force_window;
	int hello_dirty;                /* a hello is owed: the registration changed, or the peer must learn it is known */
	uint64_t hello_due, hello_last; /* when the next periodic hello is due; when the last one was handed to the link */
	int quiet;                      /* the peer has departed (its goodbye, or taken for lost) and this end's position may
					 * not send first (RDMANY_LINK_CAP_NO_SEND_FIRST): nothing goes toward it until a hello is
					 * heard (lb_quiet, lb_rx) */

	/* transmit */
	uint32_t tx_fseq, peer_ack;
	uint8_t *burst;
	size_t burst_len, burst_cap;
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
	uint8_t *op_dst;

	/* helper thread: applies and commits when the application does not call */
	pthread_t helper;
	int helper_on;
	_Atomic int helper_stop;
	_Atomic uint32_t calls;         /* progress calls of the application */
	unsigned helper_us;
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

	uint64_t st_silent;             /* peers taken for lost after the keep-alive's silence (lb_silence) */
	uint32_t st_pending_max;        /* the most frames of this end seen waiting in the link (tx_state) while it was not
					 * established, or at a keep-alive look */
	uint32_t st_close_pending;      /* frames of this end still waiting in the link when it closed toward no established
					 * peer (st_close_looked: the link told) */
	int st_close_looked;
	uint64_t st_bursts, st_tx_frames, st_rx_frames, st_ctl, st_waits, st_stray, st_helper;
	uint64_t st_stray_shut;         /* of st_stray: into caller memory mapped for receives, not open to the peer then */
	uint64_t st_open_scan, st_open_full;    /* places found only by a look at all of them; places refused (no room) */
	uint64_t st_raw_ops, st_raw_tx_direct, st_raw_tx_copy, st_raw_rx_ops, st_raw_rx_direct, st_raw_rx_copy;

	/* the places of messages the peer may write now, in that caller memory (see "What a peer may write"); last, so
	 * that the fields every frame touches stay on the pages they were on */
	uint32_t open_chain[LB_OPEN_CHAINS];    /* slot plus one; 0: an empty chain */
	struct lb_open opens[LB_MAX_OPEN];
};

/* The same, for the whole process (rdmany_debug_helper_stats): the helpers' delays, the links given up and the peers
 * taken for lost after a silence since the last reset, the bytes asked to be locked and locked for endpoints open
 * now. */
static _Atomic uint64_t lb_g_max_gap, lb_g_late, lb_g_very_late, lb_g_given_up, lb_g_given_up_ns;
static _Atomic uint64_t lb_g_peers_lost, lb_g_peers_lost_ns;
static _Atomic uint64_t lb_g_pending_max;
static _Atomic uint64_t lb_g_pin_asked, lb_g_pin_locked;
static _Atomic uint64_t lb_g_stray;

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
	st->pin_asked = atomic_load_explicit(&lb_g_pin_asked, memory_order_relaxed);
	st->pin_locked = atomic_load_explicit(&lb_g_pin_locked, memory_order_relaxed);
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

static void lb_rx(struct lb_ep *t);

/* ---- the places of messages the peer may write (see "What a peer may write" at the top) ------------- */

/* The tests' switches that put 0.1's rule back (RDMANY_TEST_WIN_*): compiled into the engine suite's own copy of
 * the library only (rdmany/engine/Makefile, RDMANY_TESTING), never into a library built to be used. */
#ifdef RDMANY_TESTING
#define LB_WIN_KEEP(t)          ((t)->win_keep)
#define LB_WIN_ANYWHERE(t)      ((t)->win_anywhere)
#else
#define LB_WIN_KEEP(t)          0
#define LB_WIN_ANYWHERE(t)      0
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
	if (t->nopen && !LB_WIN_KEEP(t)) {
		TBDBG(t, "%u place(s) of messages opened to the peer's process are closed with it", t->nopen);
		lb_open_drop_range(t, 0, 0);
	}
	t->established = 0;
	t->peer_area_log2 = 0;
	t->rx_frames_left = 0;
	t->op_left = 0;
	t->op_pad = 0;
	t->op_dst = NULL;
	t->raw_left = 0;
	t->raw_dst = NULL;
	t->peer_features = 0;
	t->ka_heard = t->ka_sent = 0;
	t->ka_moved = 0;
	if (t->lops->rx_place)
		t->lops->rx_place(t->link, NULL, 0);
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

unsigned int rdmany_link_keepalive_direct_default;
unsigned int rdmany_link_keepalive_timeout_default_ms;
void (*rdmany_link_lost_hook)(const char *spec, const char *why);
void (*rdmany_link_pass_hook)(const char *spec);
void (*rdmany_link_thread_hook)(const char *role, unsigned period_us);     /* rdmany/link.h; NULL unless a link driver sets it */

/* The peer ended without a word (no goodbye): its process is gone, or another took its place. The link
 * itself stays; whoever asked to be told of a lost peer is. */
static void lb_peer_lost(struct lb_ep *t, const char *why)
{
	if (t->established && rdmany_link_lost_hook)
		rdmany_link_lost_hook(t->link->spec, why);
}

/* The peer has departed: its goodbye came, or it is taken for lost (its process gone, or silent for the keep-alive's
 * time-out). On a position that may not send first (link.h, RDMANY_LINK_CAP_NO_SEND_FIRST: an AMD host router's), this end
 * now sends nothing until it hears a hello (lb_rx_hello ends it): the module's rule R1 keeps such an end quiet on a
 * lane that has heard nothing, but a kept lane stays heard from the peer's previous process, and frames sent toward a
 * receive ring that is gone wait in the link. The lane is then released with them, and an AMD router's next adoption
 * of it cannot restart the transmit ring over frames pending: the new exchange stalls until the next credit sync
 * (5.1 s seen; the Linux device note, 31.17). Lock held. */
static void lb_quiet(struct lb_ep *t, const char *why)
{
	if (!(t->link->caps & RDMANY_LINK_CAP_NO_SEND_FIRST) || t->quiet)
		return;
	t->quiet = 1;
	TBDBG(t, "the peer has departed (%s), and this end's position may not send first: nothing goes toward it until a "
	      "hello is heard", why);
}

static void lb_die(struct lb_ep *t, const char *why)
{
	int first = !t->dead;

	if (first) {
		uint64_t none = 0;
		fprintf(stderr, "rdmany: tb %s port %u: the link is given up: %s\n", t->link->spec, t->link->port, why);
		atomic_fetch_add_explicit(&lb_g_given_up, 1, memory_order_relaxed);
		atomic_compare_exchange_strong(&lb_g_given_up_ns, &none, now_ns());
	}
	t->dead = 1;
	lb_peer_reset(t);
	if (first && rdmany_link_lost_hook)
		rdmany_link_lost_hook(t->link->spec, why);
}

/* ---- transmit ---------------------------------------------------------------------- */

/* One frame of kind HELLO, ACK or BYE. 0, or -EAGAIN when it cannot leave now. */
static int lb_send_ctl(struct lb_ep *t, unsigned kind)
{
	uint8_t buf[RDMANY_WIRE_HELLO_LEN];
	struct rdmany_wire_bhdr h = { .magic = RDMANY_WIRE_MAGIC, .kind = (uint16_t)kind, .fseq = t->tx_fseq, .ack = t->rx_expect,
			     .len = sizeof(h), .stag = (uint32_t)t->session };

	if (t->dead)
		return -EIO;
	if (t->quiet)
		return -EAGAIN;                 /* the peer has departed and this end may not send first (lb_quiet) */
	if (t->raw_tx)
		return -EAGAIN;                 /* raw frames are leaving: the peer takes whatever comes now for data */
	/* an established peer has a window; before that a hello goes out blind */
	if (t->established && !lb_hwfc(t) && (uint32_t)(t->tx_fseq - t->peer_ack) + 1 > t->peer_window)
		return -EAGAIN;
	if (kind == TBK_HELLO) {
		uint32_t features = RDMANY_WIRE_F_RAW | (t->zc && (t->link->caps & RDMANY_LINK_CAP_HWFC) ? RDMANY_WIRE_F_HWFC : 0) |
				    (t->ka_on ? RDMANY_WIRE_F_KEEPALIVE : 0) |
				    (t->link->caps & RDMANY_LINK_CAP_KEEPS_RX ? RDMANY_WIRE_F_KEEPS_RX : 0);
		struct rdmany_wire_hello m = { t->session, t->peer_session, t->link->port,
				      (t->rx_ctrl & RDMANY_RX_COMMIT) ? (t->rx_ctrl & 0xFF) : 0, t->link->rx_window, features,
				      t->area_bus, 0 };
		h.len = RDMANY_WIRE_HELLO_LEN;
		memcpy(buf + sizeof(h), &m, sizeof(m));
	}
	memcpy(buf, &h, sizeof(h));
	int rc = t->lops->tx_ctl(t->link, buf, h.len);
	if (rc == -EAGAIN)
		return rc;
	if (rc) {
		lb_die(t, "the link refused a frame");
		return -EIO;
	}
	t->tx_fseq++;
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
			t->peer_session = 0;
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

/* Send the burst under construction. 0, or -1: dropped (link down). */
static int lb_flush(struct lb_ep *t)
{
	uint8_t *b = t->burst;
	size_t len = t->burst_len;
	struct lb_wait w = { 0, 0, 0 };

	if (!b)
		return 0;
	uint32_t frames = (uint32_t)((len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME);
	for (;;) {
		if (t->dead || !t->established) {
			t->lops->tx_put(t->link, b, 0);
			t->burst = NULL;
			return -1;
		}
		/* a hello that is owed goes first: the peer must know this end before it gets operations */
		if (!t->hello_dirty && (lb_hwfc(t) || (uint32_t)(t->tx_fseq - t->peer_ack) + frames + LB_RESERVE <= t->peer_window)) {
			/* a burst that ends in a raw operation says so in its header too: a link that
			 * carries several hosts' bursts (link_route.c) frames the raw data from it */
			struct rdmany_wire_bhdr h = { .magic = RDMANY_WIRE_MAGIC, .kind = TBK_OPS, .flags = t->flush_raw ? TBW_F_RAW : 0,
					     .fseq = t->tx_fseq, .ack = t->rx_expect, .len = (uint32_t)len,
					     .stag = (uint32_t)t->session, .raw_len = t->flush_raw };
			memcpy(b, &h, sizeof(h));
			int rc = t->lops->tx_put(t->link, b, len);
			if (rc == 0) {
				t->tx_fseq += frames;
				t->ack_sent = t->rx_expect;
				t->burst = NULL;
				t->st_bursts++;
				t->st_tx_frames += frames;
				t->st_tx_bytes += len;
				return 0;
			}
			if (rc != -EAGAIN) {
				lb_die(t, "the link refused a burst");
				continue;
			}
		}
		lb_wait(t, &w);
	}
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
			/* never more than the peer's window can take at once */
			size_t most = (size_t)(t->peer_window - LB_RESERVE) / 2 * RDMANY_LINK_FRAME;
			t->burst = b;
			t->burst_cap = cap < most ? cap : most;
			t->burst_len = sizeof(struct rdmany_wire_bhdr);
			continue;
		}
		lb_wait(t, &w);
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
				lb_wait(t, &w);
				continue;
			}
			if (want > t->peer_window - used)
				want = t->peer_window - used;
		}
		size_t take = want * RDMANY_LINK_FRAME < n ? (size_t)(want * RDMANY_LINK_FRAME) : n;
		if (direct) {
			ssize_t q = t->lops->tx_raw(t->link, src, take, &mark);
			if (q == 0) {
				lb_wait(t, &w);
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
				lb_wait(t, &w);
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
	if (n >= t->zc_min && (t->zc & (LB_ZC_TX | LB_ZC_RAW)) && (t->peer_features & RDMANY_WIRE_F_RAW)) {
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

/* Where a write to window offset off lands on this host, or NULL. *which: -1
 * the receive area, else the index of the caller memory it lands in; with NULL,
 * LB_SHUT when it falls in caller memory the peer may not write now (see "What
 * a peer may write" at the top), else -1. */
static uint8_t *lb_target(struct lb_ep *t, uint64_t off, uint64_t len, int *which)
{
	*which = -1;
	if (!t->area || !(t->rx_ctrl & RDMANY_RX_COMMIT) || len > t->window || off > t->window - len)
		return NULL;
	if (off < t->area_len && len <= t->area_len - off)
		return t->area + off;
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
	if (t->st_stray - t->st_stray_shut == 1)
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
	if (!t->raw_dst) {
		lb_stray(t, off, len, "raw", which);
		return;
	}
	if (!(t->zc & LB_ZC_RX) || !(t->link->caps & RDMANY_LINK_CAP_PLACE) || !t->lops->rx_place || len < 2 * RDMANY_LINK_FRAME)
		return;
	int *zc = which < 0 ? &t->area_zc : &t->maps[which].zc;
	if (!*zc) {
		uint8_t *va = which < 0 ? t->area : t->maps[which].va;
		size_t mlen = which < 0 ? t->area_len : t->maps[which].len;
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
		t->peer_session = m.session;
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
			t->peer_ack = h->ack;
			t->events++;
			/* once per peer process: what it said of its receive ring, for the link's kernel */
			if (t->lops->peer_keeps_rx)
				t->lops->peer_keeps_rx(t->link, (m.features & RDMANY_WIRE_F_KEEPS_RX) != 0);
			TBDBG(t, "peer port %u known and knowing this end: link established (its window %u frames, area 2^%u, "
			      "features 0x%x%s)", m.port, m.rx_window, m.area_log2, m.features,
			      lb_hwfc(t) ? ": its link holds frames back itself, no window toward it" : "");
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

static void lb_frame(struct lb_ep *t, const uint8_t *d, uint32_t len)
{
	const uint8_t *cur = d;
	uint32_t avail = len;

	t->st_rx_frames++;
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
			return;
		}
		memcpy(&h, d, sizeof(h));
		if (h.magic != RDMANY_WIRE_MAGIC || h.len < sizeof(h) || h.len > RDMANY_LINK_BURST_MAX || (h.len & 15)) {
			if (t->established)
				lb_die(t, "a frame that is not a burst header (frames lost?)");
			return;
		}
		if (h.kind == TBK_HELLO) {
			lb_rx_hello(t, &h, d, len);
			return;
		}
		if (!t->established)
			return;                 /* before the hello exchange nothing else counts */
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
			t->peer_session = 0;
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
		cur += sizeof(h);
		avail -= sizeof(h);
	}
	if (len != (t->rx_frames_left > 1 ? RDMANY_LINK_FRAME : t->rx_last_len)) {
		lb_die(t, "a frame of unexpected length inside a burst");
		return;
	}
	while (avail) {
		if (t->op_left == 0) {
			struct rdmany_wire_op op;
			if (avail < sizeof(op)) {
				lb_die(t, "a truncated operation");
				return;
			}
			memcpy(&op, cur, sizeof(op));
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
			if (op.type != RDMANY_WIRE_OP_WRITE || !op.len) {
				lb_die(t, "an unknown operation");
				return;
			}
			int which;
			t->op_dst = lb_target(t, op.off, op.len, &which);
			if (!t->op_dst)         /* outside what this host opened to the peer: dropped, as an IOMMU would refuse it */
				lb_stray(t, op.off, op.len, "write", which);
			t->op_left = op.len;
			t->op_pad = (16 - (op.len & 15)) & 15;
			continue;
		}
		uint32_t n = avail < t->op_left ? avail : (uint32_t)t->op_left;
		if (t->op_dst) {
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
		}
	}
	t->rx_expect++;
	if (--t->rx_frames_left == 0 && t->op_left)
		lb_die(t, "a burst that ends inside a write");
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
		t->peer_session = 0;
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
	lb_peer_reset(t);
	t->peer_session = 0;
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
	if (!t->ka_heard || t->rx_expect != t->ka_rx_seen) {
		t->ka_rx_seen = t->rx_expect;
		t->ka_heard = now;
	}
	if (!t->ka_sent || t->tx_fseq != t->ka_tx_seen) {
		t->ka_tx_seen = t->tx_fseq;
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
		t->ka_tx_seen = t->tx_fseq;
		t->ka_sent = now;
	}
}

/* A whole frame that carries nothing: an acknowledgement as long as a frame. A peer of any version takes it
 * for an acknowledgement. 0, -EAGAIN (no room, or raw frames are leaving), -EIO. Lock held. */
static int lb_send_pad(struct lb_ep *t)
{
	struct rdmany_wire_bhdr h = { .magic = RDMANY_WIRE_MAGIC, .kind = TBK_ACK, .fseq = t->tx_fseq, .ack = t->rx_expect,
			     .len = RDMANY_LINK_FRAME, .stag = (uint32_t)t->session };

	if (t->raw_tx)
		return -EAGAIN;
	/* never into the part of the peer's window that real traffic and acknowledgements need */
	if (!lb_hwfc(t) && (uint32_t)(t->tx_fseq - t->peer_ack) + 1 + 2 * LB_RESERVE > t->peer_window)
		return -EAGAIN;
	memcpy(t->pad, &h, sizeof(h));
	int rc = t->lops->tx_ctl(t->link, t->pad, RDMANY_LINK_FRAME);
	if (rc == -EAGAIN)
		return rc;
	if (rc) {
		lb_die(t, "the link refused a frame");
		return -EIO;
	}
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
	if (!t->kw_sent || t->tx_fseq != t->kw_tx_seen) {
		t->kw_tx_seen = t->tx_fseq;
		t->kw_sent = now;
		return;
	}
	if (now - t->kw_sent > t->kw_period_ns && lb_tx_clear(t) != 0 && lb_send_ctl(t, TBK_ACK) == 0) {
		t->kw_tx_seen = t->tx_fseq;
		t->kw_sent = now;
		t->st_kw++;
	}
}

/* Apply what arrived, answer what is owed. Lock held. */
static void lb_rx(struct lb_ep *t)
{
	const uint8_t *d;
	uint32_t len;

	for (int n = 0; n < LB_RX_BUDGET && !t->dead; n++) {
		int rc = t->lops->rx_next(t->link, &d, &len);
		if (rc == 0)
			break;
		if (rc < 0) {
			lb_die(t, "the link reported an error or lost frames");
			break;
		}
		lb_frame(t, d, len);
	}
	if (t->dead)
		return;
	if (!t->established || t->hello_dirty) {
		uint64_t now = now_ns();
		int go = t->hello_dirty || now >= t->hello_due;
		if (go && !t->established) {
			/* Toward a peer not known yet, one hello at a time (lb_tx_clear): the next once the last has
			 * left. Where the link cannot tell, a hello that is owed (one heard to answer, a registration
			 * to announce) goes at once, as before, and an unasked one every LB_HELLO_BLIND_NS instead of
			 * every LB_HELLO_NS. */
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
				if (!clear)
					go = 0;
				else if (clear < 0 && !t->hello_dirty)
					go = now >= t->hello_last + LB_HELLO_BLIND_NS;
			}
		}
		if (go) {
			if (lb_send_ctl(t, TBK_HELLO) == 0) {
				t->hello_dirty = 0;
				t->hello_last = now;
			}
			t->hello_due = now + LB_HELLO_NS;
		}
	}
	if (t->established && (uint32_t)(t->rx_expect - t->ack_sent) >= t->ack_thresh)
		lb_send_ctl(t, TBK_ACK);
	lb_keepalive(t);
}

/* ---- backend operations ------------------------------------------------------------- */

static void lb_progress(struct rdmany_ep *ep, int commit)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	atomic_fetch_add_explicit(&t->calls, 1, memory_order_relaxed);
	if (lb_trylock(t))
		return;                         /* another thread is at it */
	if (commit && t->burst && t->burst_len > sizeof(struct rdmany_wire_bhdr))
		lb_flush(t);
	lb_rx(t);
	lb_keepawake(t);
	lb_unlock(t);
}

/* While the application calls the library the helper only watches. When it
 * has not called for a period, the helper applies what arrived and lets
 * pending stores leave, and keeps at it as long as frames come in. */
static void *lb_helper(void *arg)
{
	struct lb_ep *t = arg;
	struct timespec nap = { 0, (long)t->helper_us * 1000L };
	uint32_t seen = atomic_load(&t->calls);
	void (*th)(const char *, unsigned) = rdmany_link_thread_hook;

	if (th)
		th("helper", t->helper_us);     /* the link driver's word on this thread's scheduling (link.h) */

	while (!atomic_load_explicit(&t->helper_stop, memory_order_relaxed)) {
		nanosleep(&nap, NULL);
		lb_helper_mark(t);
		uint32_t now = atomic_load_explicit(&t->calls, memory_order_relaxed);
		void (*hook)(const char *) = rdmany_link_pass_hook;
		if (hook) {
			/* work for an application that is not calling; its calls into the library are this
			 * thread's, not the application's, and must not read as "the application calls" */
			hook(t->link->spec);
			if (now == seen)
				now = seen = atomic_load_explicit(&t->calls, memory_order_relaxed);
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
			lb_rx(t);
			busy = t->st_rx_frames != before;
			t->st_helper += busy;
			lb_unlock(t);
			if (atomic_load_explicit(&t->calls, memory_order_relaxed) != seen)
				break;
			if (busy)
				lb_helper_mark(t);      /* each round of a stream applied by the helper alone is a pass */
		}
	}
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

static void lb_wc_copy(struct rdmany_ep *ep, void *dst, const void *src, size_t n)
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

static void lb_fence(struct rdmany_ep *ep)
{
	(void)ep;                               /* the stream keeps the order */
}

static void lb_uc_store(struct rdmany_ep *ep, void *dst, const void *v, size_t n)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	uint64_t bar = (uint64_t)((uint8_t *)dst - t->fake);
	if (bar < t->window || bar - t->window > t->window - n)
		return;
	if (lb_lock(t))
		return;
	lb_write(t, bar - t->window, v, n);     /* it leaves at the next commit point */
	lb_unlock(t);
}

static void lb_uc_store64(struct rdmany_ep *ep, void *dst, uint64_t v)
{
	lb_uc_store(ep, dst, &v, sizeof(v));
}

static void lb_uc_store32(struct rdmany_ep *ep, void *dst, uint32_t v)
{
	lb_uc_store(ep, dst, &v, sizeof(v));
}

static int lb_ctl_read32(struct rdmany_ep *ep, uint32_t off, uint32_t *val)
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
			t->peer_session = 0;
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

static int lb_ctl_write32(struct rdmany_ep *ep, uint32_t off, uint32_t val)
{
	struct lb_ep *t = (struct lb_ep *)ep;

	if (lb_lock(t))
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
	lb_rx(t);                               /* a hello that became due leaves now */
	lb_unlock(t);
	return 0;
}

static void *lb_map_bar(struct rdmany_ep *ep, uint64_t off, size_t len)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	if (off > t->fake_len || len > t->fake_len - off)
		return NULL;
	return t->fake + off;                   /* never dereferenced: every store goes through this backend */
}

static void lb_unmap(struct rdmany_ep *ep, void *va, size_t len)
{
	(void)ep;
	(void)va;
	(void)len;
}

static int lb_rx_alloc(struct rdmany_ep *ep, size_t len, size_t align, uint64_t want_bus, void **va, uint64_t *bus)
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
	int pin = lb_pin(t, p, len, 1);         /* the peer's writes land here, from the helper too: page by page */
	int held = lb_lock(t) == 0;
	t->area = p;
	t->area_len = len;
	t->area_bus = b;
	t->area_pin = pin;
	if (held)
		lb_unlock(t);
	*va = p;
	*bus = b;
	return 0;
}

static void lb_rx_free(struct rdmany_ep *ep, void *va, size_t len, uint64_t bus)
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
			lb_zreg(t, 1, t->area, t->area_len, 0);
		t->area_zc = 0;
		t->area = NULL;
		pin = t->area_pin;
		t->area_pin = LB_PIN_NONE;
	}
	if (held)
		lb_unlock(t);
	lb_unpin(va, len, pin);
	munmap(va, len);
}

static int lb_rx_map_user(struct rdmany_ep *ep, void *va, size_t len, uint64_t bus)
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

static int lb_rx_unmap_user(struct rdmany_ep *ep, void *va, size_t len, uint64_t bus)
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

/* The transport is about to offer the peer [bus, bus + len) as the place of a message: the peer may write it from now
 * until lb_rx_close with *handle (see "What a peer may write" at the top). 0; -ENOENT: no mapping holds it; -ENOSPC:
 * no room; -EBUSY: this thread holds the lock already (a signal handler that calls the library). On an error the
 * transport places the message elsewhere (the bounce arena). */
static int lb_rx_open(struct rdmany_ep *ep, uint64_t bus, size_t len, uint64_t *handle)
{
	struct lb_ep *t = (struct lb_ep *)ep;
	int rc = -ENOENT;

	*handle = 0;
	if (!len || len > UINT32_MAX)
		return -EINVAL;
	if (lb_lock(t))
		return -EBUSY;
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
static void lb_rx_close(struct rdmany_ep *ep, uint64_t handle)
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
static void lb_mem_note(struct rdmany_ep *ep, void *va, size_t len, int add)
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

static uint64_t lb_tx_mark(struct rdmany_ep *ep)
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

static int lb_tx_done(struct rdmany_ep *ep, uint64_t mark)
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

/* The endpoint's own memory, unlocked and given back: the padding frame, the helper's stack (the thread has been
 * joined), the structure itself. */
static void lb_release(struct lb_ep *t)
{
	size_t len = t->ep_len;
	int pin = t->ep_pin;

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

static void lb_close(struct rdmany_ep *ep)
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
	      "peer), %llu passes of the helper thread with frames; the helper's longest "
	      "time between two passes %llu us, %llu passes later than 100 ms, %llu later than 1 s; memory locked for it "
	      "%llu of %llu bytes asked%s",
	      (unsigned long long)t->st_bursts, (unsigned long long)t->st_tx_frames,
	      (unsigned long long)t->st_rx_frames, (unsigned long long)t->st_ctl, (unsigned long long)t->st_waits,
	      (unsigned long long)t->st_stray, (unsigned long long)t->st_stray_shut, (unsigned long long)t->st_helper,
	      (unsigned long long)(t->hp_max_gap / 1000),
	      (unsigned long long)t->hp_late, (unsigned long long)t->hp_very_late, (unsigned long long)t->st_pin_locked,
	      (unsigned long long)t->st_pin_asked, t->pin_on ? "" : " (RDMANY_LINK_HELPER_PIN=0)");
	if (t->st_silent)
		TBDBG(t, "peers taken for lost after the keep-alive's silence, the link kept: %llu",
		      (unsigned long long)t->st_silent);
	if (t->st_open_scan || t->st_open_full || t->nopen)
		TBDBG(t, "places of messages: %u still open at close, %llu writes found theirs only by a look at all of them, "
		      "%llu receives bounced for want of room", t->nopen, (unsigned long long)t->st_open_scan,
		      (unsigned long long)t->st_open_full);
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
	if (t->st_raw_ops || t->st_raw_rx_ops)
		TBDBG(t, "raw operations: %llu sent (%llu bytes straight from caller memory, %llu copied), %llu received "
		      "(%llu bytes straight into place, %llu copied)", (unsigned long long)t->st_raw_ops,
		      (unsigned long long)t->st_raw_tx_direct, (unsigned long long)t->st_raw_tx_copy,
		      (unsigned long long)t->st_raw_rx_ops, (unsigned long long)t->st_raw_rx_direct,
		      (unsigned long long)t->st_raw_rx_copy);
	if (held)
		lb_unlock(t);
	t->lops->close(t->link);
	if (t->fake)
		munmap(t->fake, t->fake_len);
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

static int lb_open_on(const struct rdmany_link_ops *lops, const struct rdmany_backend_ops *bops, const char *spec, struct rdmany_ep **out)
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
	t->kw_period_ns = (uint64_t)t->link->keep_frame_us * 1000ull;
	if (t->link->keep_warm_mbps && (t->pad = lb_pages(t, lb_whole_pages(RDMANY_LINK_FRAME), &t->pad_pin))) {
		t->pad_len = lb_whole_pages(RDMANY_LINK_FRAME);
		t->warm_bps = (uint64_t)t->link->keep_warm_mbps * 1000000ull;
	}
	t->window_log2 = (v = getenv("RDMANY_LINK_WINDOW_LOG2")) && *v ? (unsigned)strtoul(v, NULL, 0) : 25;
	if (t->window_log2 < 18 || t->window_log2 > 31)
		t->window_log2 = 25;
	t->window = 1ull << t->window_log2;
	t->force_window = (v = getenv("RDMANY_LINK_PEER_WINDOW")) && *v ? (uint32_t)strtoul(v, NULL, 0) : 0;
	t->stall_ns = ((v = getenv("RDMANY_LINK_STALL_MS")) && *v ? strtoull(v, NULL, 0) : 30000ull) * 1000000ull;
#ifdef RDMANY_TESTING
	t->win_keep = (v = getenv("RDMANY_TEST_WIN_KEEP_PEER")) && *v && atoi(v) != 0;
	t->win_anywhere = (v = getenv("RDMANY_TEST_WIN_ANYWHERE")) && *v && atoi(v) != 0;
#endif
	t->zc = (v = getenv("RDMANY_LINK_ZC")) && *v ? (unsigned)strtoul(v, NULL, 0) & 7 : 0;
	t->zc_min = (v = getenv("RDMANY_LINK_ZC_MIN")) && *v ? (size_t)strtoull(v, NULL, 0) : 32768;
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
	/* on a link whose path can break while both ends live, and on any link if asked: it is also what
	 * tells an end that its peer ended without a word (lb_silence) */
	t->ka_on = t->ka_period_ns && ((t->link->caps & RDMANY_LINK_CAP_KEEPALIVE) ||
				       ((v = getenv("RDMANY_LINK_KEEPALIVE_DIRECT")) && *v ? atoi(v) != 0
											    : rdmany_link_keepalive_direct_default != 0));
	if (t->zc_min < 2 * RDMANY_LINK_FRAME)
		t->zc_min = 2 * RDMANY_LINK_FRAME;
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
	t->ep.info.caps = RDMANY_CAP_CHOOSE_BUS | RDMANY_CAP_MAP_USER | RDMANY_CAP_OWN_STORES | RDMANY_CAP_PROGRESS;
	TBDBG(t, "link %s (%s): port %u, peer port %u, cable %u, receive window %u frames, session %016llx, zero copy 0x%x "
	      "(link capabilities 0x%x)", t->link->spec, lops->name, t->link->port, t->link->peer_port, t->link->cable_id,
	      t->link->rx_window, (unsigned long long)t->session, t->zc, t->link->caps);
	int held = lb_lock(t) == 0;
	lb_rx(t);                               /* the first hello */
	if (held)
		lb_unlock(t);
	t->helper_us = (v = getenv("RDMANY_TB_HELPER_US")) && *v ? (unsigned)strtoul(v, NULL, 0) : 1000;
	if (t->helper_us && lb_helper_start(t))
		t->helper_on = 1;
	*out = &t->ep;
	return 0;
}

#define LB_BACKEND(NAME, STR, LOPS) \
	static int NAME##_enumerate(char specs[][RDMANY_SPEC_MAX], int max) { return (LOPS).enumerate(specs, max); } \
	static int NAME##_open(const char *spec, struct rdmany_ep **out); \
	const struct rdmany_backend_ops NAME = { \
		.name = STR, .enumerate = NAME##_enumerate, .open = NAME##_open, .close = lb_close, \
		.ctl_read32 = lb_ctl_read32, .ctl_write32 = lb_ctl_write32, \
		.map_uc = lb_map_bar, .map_wc = lb_map_bar, .unmap = lb_unmap, \
		.rx_alloc = lb_rx_alloc, .rx_free = lb_rx_free, .rx_map_user = lb_rx_map_user, .rx_unmap_user = lb_rx_unmap_user, \
		.rx_open = lb_rx_open, .rx_close = lb_rx_close, \
		.wc_copy = lb_wc_copy, .fence = lb_fence, .uc_store64 = lb_uc_store64, .uc_store32 = lb_uc_store32, \
		.progress = lb_progress, .mem_note = lb_mem_note, .tx_mark = lb_tx_mark, .tx_done = lb_tx_done, \
	}; \
	static int NAME##_open(const char *spec, struct rdmany_ep **out) { return lb_open_on(&(LOPS), &NAME, spec, out); }

LB_BACKEND(rdmany_backend_sim, "sim", rdmany_link_sim)
LB_BACKEND(rdmany_backend_sim_route, "sim-route", rdmany_link_route_sim)
LB_BACKEND(rdmany_backend_sim_lanes, "sim-lanes", rdmany_link_stripe_sim)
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
