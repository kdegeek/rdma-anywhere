// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * transport.c - rdma-anywhere message transport (the engine's design notes, sections 5 to 7).
 *
 * Per peer: a receive area in this host's memory that the peer writes through
 * its window, and a window through which this host writes the peer's area.
 * The first 16 KiB of an area is the writer's outbound block: a header and
 * seven channel slots, each with a ring of records (messages sent) and a ring
 * of credits (receives posted). Payload goes to the offset a credit names.
 */
#define _GNU_SOURCE
#include "rdmany/transport.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "rdmany/ctlpage.h"
#include "rdmany/glue.h"

#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <pthread/qos.h>
#endif

#define RDMANY_BUS_BASE_DEFAULT   0x8000000000ull
#define RDMANY_SLOW_PERIOD_MS     1000             /* control page look while idle (RDMANY_SLOW_CHECK_MS) */
#define RDMANY_ATTACH_PERIOD_NS   2000000ull       /* control page look while connecting */
#define RDMANY_MAX_REGIONS        256

enum { P_NONE = 0, P_REGISTERED, P_UP };
/* C_INIT: bound, the window not up yet. C_PAGED: this end's page of the table (its own index's) is backed and its
 * bit published; waiting for the peer's header and its bit for the peer queue pair's page. C_OPEN: this end's slot
 * written in the peer's memory; waiting for the peer's slot at this end's index, and for that slot to echo this end's
 * (RDMANY_CH_ECHO_GEN). */
enum { C_INIT = 0, C_PAGED, C_OPEN, C_UP, C_DEAD };
/* Why a channel in C_OPEN is not up yet, as its last look found the peer's slot at its index (rdmany_chan_waiting):
 * W_NONE no slot of these numbers there (or none looked at yet); W_NO_ECHO open, the reverse numbers, no echo yet (its
 * writer has not looked since this end's slot came); W_OLD_ECHO open, the reverse numbers, the echo of another slot of
 * this end's (an earlier binding of the same number); W_CLOSED the reverse numbers, closed. */
enum { W_NONE = 0, W_NO_ECHO, W_OLD_ECHO, W_CLOSED };

struct rdmany_ext {
	uint64_t off, len;
};

struct rdmany_alloc {
	struct rdmany_ext *free;
	unsigned n, cap;
	uint64_t start, end;
	uint64_t rover;       /* next-fit: where the previous extent ended */
	uint64_t rotate;      /* 0 first fit; else the span the rover walks before it wraps */
};

struct rdmany_region {
	void *va;
	size_t len;
	int64_t off;          /* window offset, or -1: cannot be mapped for this peer */
	unsigned refs;        /* receives placed in it whose credit may be out (place, bounce_release) */
	uint8_t dying;        /* deregistered while refs > 0: unmapped, its window range kept until they complete */
};

struct rdmany_rq_entry {
	uint64_t cookie;
	struct rdmany_iov iov[RDMANY_MAX_IOV];
	int niov;
	uint32_t cap;         /* capacity advertised */
	uint64_t off;         /* window offset of the placement */
	uint32_t alen;        /* bounce bytes allocated */
	uint8_t direct;
	uint8_t placed;
	uint8_t posted;       /* the application's receive is bound to this entry */
	uint8_t eager;        /* an eager credit was issued for this entry */
	uint8_t upgrade;      /* the posted form of the credit is still to be placed and stored */
	uint8_t shared;       /* an unbound credit of a channel fed by a shared receive queue (rdmany_chan_offer): its
			       * receive is chosen when the message has come (rdmany_chan_take) */
	uint32_t want;        /* capacity of the posted receive (shared: of the credit to offer) */
	uint64_t eoff;        /* extent of the eager credit */
	uint32_t ealen, ecap;
	void *region;         /* the registered region that holds iov[0], or NULL */
	size_t region_len;
	uint64_t xh;          /* the backend's handle of the place of a direct placement (rx_open), until closed; 0: none */
	uint32_t keys[RDMANY_MAX_IOV];     /* the keys its entries name (rdmany_chan_forget_recv); 0: none */
	uint8_t dead;         /* its memory was deregistered (rdmany_chan_forget_recv, rdmany_chan_post_recv_dead): nothing of
	                       * its message is stored, and it completes RDMANY_RX_DEAD */
	uint8_t dref;         /* it holds a reference on the region it is placed in (rdmany_region.refs) */
};

/* state, remote_session and epoch (and the node's mgr_epoch) change under the node lock only, and are read without
 * it: by chan_idle on every idle poll (it acts on a loss only after looking again under the lock, and a channel whose
 * look passed on a value about to change is caught by the epoch at its next poll), by find_peer and by
 * rdmany_node_forget_region. The stores are relaxed atomic stores and the reads without the lock relaxed atomic loads:
 * the same instructions as plain ones on x86-64 and arm64, and no data race in C11 terms (ThreadSanitizer reported
 * peer_forget against chan_idle in two-threads). */
struct rdmany_peer {
	struct rdmany_node *node;
	unsigned slot;
	uint32_t port;
	int state;
	uint8_t *area;            /* my memory: the peer's header page, the table it writes, then the bounce arena */
	uint8_t *hdr;             /* the peer's header page in my memory (the area's start) */
	size_t area_len;
	unsigned area_log2;       /* size registered with the manager */
	uint64_t area_bus;
	uint8_t *win_uc;          /* the peer's memory: my header page */
	uint8_t *win_tab;         /* the peer's memory: the table I write, mapped once its header said its size */
	size_t win_tab_len;
	uint8_t *win_wc;          /* the peer's memory from its payload base up */
	size_t win_wc_len;
	unsigned peer_k;          /* from the peer's header as last learnt: its index width */
	uint64_t peer_payload;    /* and its payload base (a window offset) */
	int paired;               /* the pair's allocators are made (pair_make, at the first binding toward the peer) */
	uint64_t bm[RDMANY_HDR_BITMAP_LEN / 8];    /* the pages of the table in my memory that I backed (published in my
	                                         * header in the peer's memory); never cleared while the area lives */
	unsigned st_pages, st_early;            /* table pages backed; writes found in a page before it was backed */
	uint64_t eager_held;      /* bytes of bounce extents held by eager credits of the pair's channels (lock) */
	uint64_t st_eager_max, st_bounce_hwm;   /* the most eager bytes held; the farthest the arena was reached */
	uint64_t remote_session;  /* the peer's session as last learnt from its header; 0: none, or given up */
	unsigned epoch;           /* incremented when the peer is seen gone or its session changes */
	struct rdmany_chan *chans;   /* the channels bound toward this peer (struct rdmany_chan's next_on_peer) */
	uint64_t refused_session;  /* a session whose header has another version or layout (peer_header_ours); 0: none */
	uint64_t closed_told;      /* the session of the closed header last told to the back end (peer_closed_tell) */
	char refused_why[160];     /* why, in the words a queue pair's failure is told with */
	atomic_flag lock;         /* allocators and regions */
	struct rdmany_alloc bounce, direct;
	struct rdmany_region regions[RDMANY_MAX_REGIONS];
	unsigned nregions;
	uint64_t next_ctl_ns;
	uint64_t next_gone_ns;    /* the next look at the control page for this peer's window by a channel that waits for
	                           * its slot (chan_open_gone): one per period for all of them */
};

/* Per-stage accounting, RDMANY_PROF=1 (docs, section 13). One row per size
 * class (class k holds messages of 2^(k-1)+1 .. 2^k bytes; class 0: empty). */
#define RDMANY_PROF_CLASSES 26

struct rdmany_prof_row {
	uint64_t tx_n, tx_copy, tx_fence, tx_rec;       /* ticks */
	uint64_t tx_wait_n, tx_wait;                    /* sends that found no credit at first; first try to success */
	uint64_t rx_n, rx_copy;
};

struct rdmany_prof {
	struct rdmany_prof_row row[RDMANY_PROF_CLASSES];
	uint64_t cred_n, cred_store;                    /* credit stores */
	uint64_t eager_n, eager_used, eager_replaced;   /* eager credits issued, used by the peer, replaced */
	uint64_t poll_empty, poll_hit;                  /* rdmany_chan_poll_recv calls */
	uint64_t wait_since;                            /* tick of the first failed try of the pending send */
};

struct rdmany_chan {
	struct rdmany_node *node;
	struct rdmany_peer *peer;
	uint32_t src_qpn, dst_qpn;
	int state;
	unsigned own_idx, dst_idx, epoch, mgr_epoch;   /* own_idx: of src_qpn (this end's k); dst_idx: of dst_qpn (the
	                                                * peer's k), 0 until the peer's header is known */
	struct rdmany_chan *next_on_peer;
	uint8_t *l_slot;          /* my slot in the peer's memory (stores only) */
	const uint8_t *r_slot;    /* the peer's slot in my memory (loads only) */
	uint32_t r_gen;
	uint32_t l_gen;           /* my slot's generation (RDMANY_CH_GEN), from its set-up */
	uint32_t echoed;          /* the generation of the peer's slot that my slot echoes (RDMANY_CH_ECHO_GEN); 0: none */
	int waiting;              /* why the last look did not bring the channel up (W_*, rdmany_chan_waiting) */
	uint64_t tx_seq;          /* messages sent */
	uint64_t rma_session;     /* the session of this channel's binding: the back end's peer session (rdmany_rma_ops.session)
	                           * as read at the start of the call that wrote its slot, then of the call that brought it
	                           * up (chan_slow); 0 before. What a write with immediate's record is matched under
	                           * (chan_consume), what its sends and credits are tagged with (rdmany_tx_session), and the
	                           * only session its receives are placed for (chan_session_now, rx_open) */
	uint64_t clears;          /* the back end's count of clears of the receive area when the channel came up
	                           * (chan_consume) */
#ifdef RDMANY_TESTING
	int forge;                /* RDMANY_TEST_IMM_FORGE (chan_forge_read): this channel's next record of that kind is
	                           * forged, once */
	uint32_t forge_val;
#endif
	unsigned flags;           /* RDMANY_CHAN_* */
	int peer_acks;            /* the peer asked for RDMANY_CH_TAKEN */
	uint64_t taken;           /* the peer's RDMANY_CH_TAKEN as last read: never decreases */
	struct rdmany_rq_entry *rq;
	unsigned rq_cap;
	uint64_t rq_posted, rq_adv, rq_done;
	uint64_t drain_to;        /* once dead: the messages up to this one (rq_done's count) had arrived whole when it died
	                           * and are still taken (chan_next_dead); rq_done when nothing is to be taken */
	unsigned eager_max;       /* credits issued ahead of the application's receives (RDMANY_EAGER) */
	unsigned upgrades;        /* entries whose posted credit could not be placed yet */
	uint32_t last_cap;        /* capacity of the last posted receive: the size of eager credits */
	unsigned idle;
	uint64_t next_slow_ns;
	uint64_t stall_since_ns;        /* no credit out and none can be placed, since then (advertise) */
	int stall_said;
	int peer_closed;                /* the channel died because the peer closed in order (rdmany_chan_peer_closed) */
	char refused[160];              /* "": not refused; else it died because its peer runs another release of the
	                                 * library (rdmany_chan_refused) */
	uint64_t slow_rx_mark;    /* messages received when the control page was last due */
	uint64_t slow_tx_mark;    /* and messages sent */
	struct rdmany_stats stats;
	struct rdmany_prof *prof;    /* NULL unless RDMANY_PROF */
};

struct rdmany_node {
	struct rdmany_link_ep *ep;
	const struct rdmany_backend_ops *ops;
	uint32_t port, cable_id, generation, link;
	unsigned window_log2, nslots, bounce_log2;
	unsigned qpn_bits;        /* k of this endpoint's queue pair numbers (rdmany_node_info.qpn_bits) */
	uint64_t bounce_rotate;
	uint64_t window, bus_base;
	uint64_t session;
	int direct;
	size_t max_msg;
	unsigned connect_timeout_ms;
	uint32_t hdr_version;     /* the header's version and layout this library writes and accepts: RDMANY_HDR_VERSION_VALUE */
	uint32_t hdr_layout;      /* and RDMANY_LAYOUT(RDMANY_RING_LEN, qpn_bits) (tests: RDMANY_TEST_HDR_VERSION, _LAYOUT) */
	long slow_check_ms;
	int lazy_credits;
	unsigned eager;           /* RDMANY_EAGER */
	size_t eager_bytes;       /* RDMANY_EAGER_MAX_BYTES, 0: no limit */
	uint64_t eager_pair;      /* RDMANY_EAGER_PAIR_BYTES: eager bytes held toward one peer, all its channels */
	int prof;                 /* RDMANY_PROF */
	int qos;                  /* RDMANY_QOS: 0 leave, 1 user-interactive, 2 user-initiated, 3 background */
	int detached;
	unsigned mgr_epoch;       /* incremented when the manager is seen to have restarted (as struct rdmany_peer's epoch) */
	struct rdmany_node *next_open;     /* the list of open nodes, detached at exit (node_track); under g_nodes_lock */
	pid_t pid;                /* the process that opened it (node_track): the only one that detaches it at exit */
	uint32_t chan_gen;        /* RDMANY_CH_GEN of the slots this node writes: a new value at each slot set-up, never 0,
	                           * from a random start (rdmany_node_open) */
	uint64_t payload;         /* this end's payload base: RDMANY_TABLE + its table (2^qpn_bits slots) */
	size_t area_len;          /* a pair's area: header page, table and bounce arena (area_size) */
	int no_page_wait;         /* tests: write a slot without the peer's page bit (RDMANY_TEST_NO_PAGE_WAIT) */
	const uint64_t *rx_clears;      /* the back end's count of clears of the receive area (backend.h, rx_clears);
	                                 * NULL: it never clears it */
#ifdef RDMANY_TESTING
	long test_consume_nap_ms; /* RDMANY_TEST_CONSUME_NAP_MS: the next message taken naps this long before its copy */
	long test_send_nap_ms;    /* RDMANY_TEST_SEND_NAP_MS: the next send of two entries or more naps this long between
	                           * the copies of its first and second */
	long test_look_nap_ms;    /* RDMANY_TEST_LOOK_NAP_MS: the first look of an established channel that finds its peer
	                           * moved (chan_idle) naps this long before it acts, once: what the channel placed and
	                           * offered just before (a poll's credits) stays so meanwhile */
	int test_place_any;       /* RDMANY_TEST_PLACE_ANY_SESSION=1: receives are placed and offered whatever the back end's
	                           * peer session is now, and credits go untagged (chan_session_now's rule off: must-fail
	                           * runs of rv-peer-restart-place-*) */
	int test_closed;          /* RDMANY_TEST_KEEP_FREED=1: closed (rdmany_node_close), its struct kept: rdmany_chan_test_node_closed */
#endif
	pthread_mutex_t lock;
	struct rdmany_peer *peers;   /* nslots of them, as the control page's LAYOUT announces (at most RDMANY_CTL_MAX_SLOTS) */
};

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* A cheap monotonic tick for the profile: 41.7 ns on Apple silicon (24 MHz),
 * the TSC on x86. Sums over many messages average the granularity out. */
static inline uint64_t prof_ticks(void)
{
#if defined(__APPLE__)
	return mach_absolute_time();
#elif defined(__x86_64__)
	return __builtin_ia32_rdtsc();
#else
	return now_ns();
#endif
}

/* The tick's length is measured once per process. Its first readers may be several threads at once (channels closed
 * on two threads, the verbs profile at exit, a tool): each used to measure it into a plain static that the others read
 * meanwhile (a data race, and on x86-64 a 20 ms calibration per thread that got there before the first had stored). */
static double g_ns_per_tick;
static pthread_once_t g_ns_per_tick_once = PTHREAD_ONCE_INIT;

static void prof_calibrate(void)
{
#if defined(__APPLE__)
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	g_ns_per_tick = (double)tb.numer / (double)tb.denom;
#elif defined(__x86_64__)
	uint64_t n0 = now_ns(), t0 = prof_ticks();
	while (now_ns() - n0 < 20000000ull)
		;
	g_ns_per_tick = (double)(now_ns() - n0) / (double)(prof_ticks() - t0);
#else
	g_ns_per_tick = 1.0;
#endif
}

static double prof_ns_per_tick(void)
{
	pthread_once(&g_ns_per_tick_once, prof_calibrate);
	return g_ns_per_tick;
}

static inline unsigned prof_class(size_t len)
{
	unsigned k = 0;
	while (k < RDMANY_PROF_CLASSES - 1 && ((size_t)1 << k) < len)
		k++;
	return len ? k : 0;
}

/* RDMANY_QOS: the calling thread asks for a quality-of-service class once.
 * A thread that sends or polls belongs on a performance core (macOS). */
static void thread_qos(int mode)
{
#if defined(__APPLE__)
	static __thread int done;
	if (done == mode)
		return;
	done = mode;
	pthread_set_qos_class_self_np(mode == 1 ? QOS_CLASS_USER_INTERACTIVE : mode == 2 ? QOS_CLASS_USER_INITIATED
				      : QOS_CLASS_BACKGROUND, 0);
#else
	(void)mode;
#endif
}

uint64_t rdmany_prof_ticks(void)
{
	return prof_ticks();
}

double rdmany_prof_ns_per_tick(void)
{
	return prof_ns_per_tick();
}

int rdmany_chan_debug_window(struct rdmany_chan *c, void **wc_base, size_t *wc_len, size_t *peer_area_len);
int rdmany_chan_debug_area(struct rdmany_chan *c, void **area, size_t *area_len, uint64_t *bus);

static void spin_lock(atomic_flag *f)
{
	while (atomic_flag_test_and_set_explicit(f, memory_order_acquire))
		rdmany_arch_pause();
}

static void spin_unlock(atomic_flag *f)
{
	atomic_flag_clear_explicit(f, memory_order_release);
}

/* What other threads read without the node lock (see struct rdmany_peer): stored this way, under the lock. */
static inline void peer_set_state(struct rdmany_peer *p, int state)
{
	__atomic_store_n(&p->state, state, __ATOMIC_RELAXED);
}

static inline void peer_set_session(struct rdmany_peer *p, uint64_t session)
{
	__atomic_store_n(&p->remote_session, session, __ATOMIC_RELAXED);
}

static inline void peer_next_epoch(struct rdmany_peer *p)
{
	__atomic_store_n(&p->epoch, p->epoch + 1, __ATOMIC_RELAXED);
}

/* How long binding a queue pair waits for the window toward its peer when the environment does not say.
 * A caller whose applications bring their two ends up one after the other (the glue for rdma-core) sets 0:
 * the binding returns at once and the channel comes up when the peer is there; sends and receives wait. */
unsigned int rdmany_connect_timeout_default_ms = 30000;

static long env_long(const char *name, long def)
{
	const char *v = getenv(name);
	return v && *v ? strtol(v, NULL, 0) : def;
}

/* Read first by whichever thread gets there: atomic, as peer_wait_ns in verbs_front.c (each first reader stores
 * the same value). */
static int debug_on(void)
{
	static _Atomic int cached = -1;
	int on = atomic_load_explicit(&cached, memory_order_relaxed);
	if (on < 0) {
		on = env_long("RDMANY_DEBUG", 0) != 0;
		atomic_store_explicit(&cached, on, memory_order_relaxed);
	}
	return on;
}

#define DBG(...) do { if (debug_on()) { fprintf(stderr, "rdmany: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- extent allocator ----------------------------------------------------- */

static int alloc_init(struct rdmany_alloc *a, uint64_t start, uint64_t end)
{
	a->cap = 64;
	a->free = malloc(sizeof(*a->free) * a->cap);
	if (!a->free)
		return -ENOMEM;
	a->start = start;
	a->end = end;
	a->rover = start;
	a->rotate = 0;
	a->n = 0;
	if (end > start) {
		a->free[0].off = start;
		a->free[0].len = end - start;
		a->n = 1;
	}
	return 0;
}

/* Next fit inside [start, start + rotate): successive extents walk that span
 * instead of reusing the lowest free address (RDMANY_BOUNCE_ROTATE, perf
 * experiment: where a message lands relative to what the receiving core
 * holds in its cache). Falls back to first fit when nothing fits there. */
static int64_t alloc_get_rotating(struct rdmany_alloc *a, uint64_t len)
{
	uint64_t limit = a->rotate >= a->end - a->start ? a->end : a->start + a->rotate;

	for (int pass = 0; pass < 2; pass++) {
		if (a->rover < a->start || a->rover + len > limit)
			a->rover = a->start;
		for (unsigned i = 0; i < a->n; i++) {
			uint64_t off = a->free[i].off, end = off + a->free[i].len;
			uint64_t at = off < a->rover ? a->rover : off;

			if (at >= end || end - at < len || at + len > limit)
				continue;
			if (at == off) {
				a->free[i].off += len;
				a->free[i].len -= len;
				if (!a->free[i].len) {
					memmove(&a->free[i], &a->free[i + 1], sizeof(*a->free) * (a->n - i - 1));
					a->n--;
				}
			} else if (at + len == end) {
				a->free[i].len -= len;
			} else {
				if (a->n == a->cap)
					return -1;      /* no room to split: the caller falls back */
				memmove(&a->free[i + 2], &a->free[i + 1], sizeof(*a->free) * (a->n - i - 1));
				a->free[i + 1].off = at + len;
				a->free[i + 1].len = end - (at + len);
				a->free[i].len = at - off;
				a->n++;
			}
			a->rover = at + len;
			return (int64_t)at;
		}
		if (a->rover == a->start)
			break;
		a->rover = a->start;        /* wrap once */
	}
	return -1;
}

static int64_t alloc_get(struct rdmany_alloc *a, uint64_t len)
{
	if (a->rotate) {
		int64_t off = alloc_get_rotating(a, len);
		if (off >= 0)
			return off;
	}
	for (unsigned i = 0; i < a->n; i++) {
		if (a->free[i].len >= len) {
			uint64_t off = a->free[i].off;
			a->free[i].off += len;
			a->free[i].len -= len;
			if (!a->free[i].len) {
				memmove(&a->free[i], &a->free[i + 1], sizeof(*a->free) * (a->n - i - 1));
				a->n--;
			}
			return (int64_t)off;
		}
	}
	return -1;
}

static void alloc_put(struct rdmany_alloc *a, uint64_t off, uint64_t len)
{
	unsigned i = 0;
	while (i < a->n && a->free[i].off < off)
		i++;
	int merge_prev = i > 0 && a->free[i - 1].off + a->free[i - 1].len == off;
	int merge_next = i < a->n && off + len == a->free[i].off;
	if (merge_prev && merge_next) {
		a->free[i - 1].len += len + a->free[i].len;
		memmove(&a->free[i], &a->free[i + 1], sizeof(*a->free) * (a->n - i - 1));
		a->n--;
	} else if (merge_prev) {
		a->free[i - 1].len += len;
	} else if (merge_next) {
		a->free[i].off = off;
		a->free[i].len += len;
	} else {
		if (a->n == a->cap) {
			struct rdmany_ext *grown = realloc(a->free, sizeof(*a->free) * a->cap * 2);
			if (!grown)
				return;         /* the extent is lost; the arena shrinks */
			a->free = grown;
			a->cap *= 2;
		}
		memmove(&a->free[i + 1], &a->free[i], sizeof(*a->free) * (a->n - i));
		a->free[i].off = off;
		a->free[i].len = len;
		a->n++;
	}
}

/* ---- control page --------------------------------------------------------- */

static int ctl_rd(struct rdmany_node *n, uint32_t off, uint32_t *v)
{
	int rc = n->ops->ctl_read32(n->ep, off, v);
	/* All ones is what a read returns when nobody answers it (the manager is
	 * gone or late): never a register value to act on. */
	if (!rc && *v == 0xFFFFFFFFu && off != RDMANY_CTL_MAGIC && off != RDMANY_CTL_SCRATCH && off != RDMANY_CTL_GENERATION &&
	    (off < RDMANY_CTL_PEER_BASE || (off & (RDMANY_CTL_PEER_STRIDE - 1)) == RDMANY_PEER_STATE))
		return -EIO;
	return rc;
}

static int ctl_wr(struct rdmany_node *n, uint32_t off, uint32_t v)
{
	return n->ops->ctl_write32(n->ep, off, v);
}

/* For tools that need DMA memory of their own on the attached endpoint (the
 * DMA engine experiments): the backend's handle. */
struct rdmany_link_ep *rdmany_node_debug_ep(struct rdmany_node *n)
{
	return n->ep;
}

/* Stage R2 of the cable backends: the link's count of units of this channel given up on more than `retries` times
 * (transport.h). The channel is named by its queue pair's index, as rdmany_chan_send names it in rdmany_tx_owner. */
__thread unsigned rdmany_tx_owner;       /* rdmany/backend.h */
__thread uint64_t rdmany_tx_session;     /* rdmany/backend.h */

uint32_t rdmany_chan_link_over(const struct rdmany_chan *c, unsigned retries)
{
	struct rdmany_node *n = c->node;

	return n->ops->link_over ? n->ops->link_over(n->ep, retries, c->own_idx) : 0;
}

int rdmany_node_debug_slot_area(struct rdmany_node *n, unsigned slot, uint32_t *port, void **va, size_t *len, uint64_t *bus)
{
	if (slot >= n->nslots || slot >= RDMANY_CTL_MAX_SLOTS || !n->peers[slot].area)
		return -ENOENT;
	*port = n->peers[slot].port;
	*va = n->peers[slot].area;
	*len = n->peers[slot].area_len;
	*bus = n->peers[slot].area_bus;
	return 0;
}

int rdmany_node_ctl_read(struct rdmany_node *node, uint32_t off, uint32_t *val)
{
	pthread_mutex_lock(&node->lock);
	int rc = ctl_rd(node, off, val);
	pthread_mutex_unlock(&node->lock);
	return rc;
}

int rdmany_node_ctl_write(struct rdmany_node *node, uint32_t off, uint32_t val)
{
	pthread_mutex_lock(&node->lock);
	int rc = ctl_wr(node, off, val);
	pthread_mutex_unlock(&node->lock);
	return rc;
}

static int peer_register(struct rdmany_peer *p)
{
	struct rdmany_node *n = p->node;
	int rc;
	if ((rc = ctl_wr(n, RDMANY_CTL_PEER(p->slot, RDMANY_PEER_RX_ADDR_LO), (uint32_t)p->area_bus)) ||
	    (rc = ctl_wr(n, RDMANY_CTL_PEER(p->slot, RDMANY_PEER_RX_ADDR_HI), (uint32_t)(p->area_bus >> 32))) ||
	    (rc = ctl_wr(n, RDMANY_CTL_PEER(p->slot, RDMANY_PEER_RX_CTRL), RDMANY_RX_COMMIT | p->area_log2)))
		return rc;
	uint32_t state = 0;
	if ((rc = ctl_rd(n, RDMANY_CTL_PEER(p->slot, RDMANY_PEER_STATE), &state)))
		return rc;
	unsigned refusal = RDMANY_PS_REFUSAL(state);
	if (refusal == RDMANY_REFUSE_ALIGN || refusal == RDMANY_REFUSE_SIZE) {
		fprintf(stderr, "rdmany: port %u: the manager refused the receive area for peer %u (code %u)\n",
			n->port, p->port, refusal);
		return -EINVAL;
	}
	return 0;
}

/* Allocate and register the receive area of one peer slot. */
static int peer_setup(struct rdmany_peer *p)
{
	struct rdmany_node *n = p->node;
	uint32_t caps = n->ep->info.caps;
	uint64_t want = 0;
	size_t align;
	int rc;

	p->area_len = n->area_len;
	if (caps & RDMANY_CAP_CHOOSE_BUS) {
		/* The whole window range is this slot's in bus space; only the header page,
		 * the table, the bounce arena and direct mappings are ever mapped in it. */
		want = n->bus_base + (uint64_t)p->slot * n->window;
		align = n->window;
		p->area_log2 = n->window_log2;
	} else {
		align = p->area_len;
		p->area_log2 = n->bounce_log2;
	}
	void *va = NULL;
	rc = n->ops->rx_alloc(n->ep, p->area_len, align, want, &va, &p->area_bus);
	if (rc)
		return rc;
	p->area = va;
	p->hdr = va;
	if (n->ops->rx_allow) {
		/* the back end applies the peer's writes and refuses those into pages it was not told of (a cable): the
		 * header page and the bounce arena now, each page of the table when a binding backs it (page_back, its
		 * bit). Otherwise a peer that wrote every page would make this host back, and lock, the whole table:
		 * 128 MiB per peer at k = 16 */
		n->ops->rx_allow(n->ep, va, RDMANY_BLOCK_SIZE, 0);
		n->ops->rx_allow(n->ep, (uint8_t *)va + n->payload, p->area_len - n->payload, 1);   /* raw stores too */
	} else {
		/* the area is one allocation the peer writes directly: every page of the table has memory behind it
		 * from now on, and the peer may write any slot of it (the bitmap says so at once: no wait at a binding) */
		for (unsigned page = 0; page < (1u << n->qpn_bits) >> (RDMANY_PAGE_LOG2 - RDMANY_SLOT_LOG2) || page == 0; page++)
			p->bm[page / 64] |= 1ull << (page % 64);
	}
	if (p->area_bus & (align - 1)) {
		fprintf(stderr, "rdmany: receive area at bus 0x%llx is not aligned to 0x%zx\n",
			(unsigned long long)p->area_bus, align);
		return -EINVAL;
	}
	if ((rc = peer_register(p)))
		return rc;
	peer_set_state(p, P_REGISTERED);
	DBG("port %u: peer slot %u = port %u, area %zu bytes at bus 0x%llx", n->port, p->slot, p->port,
	    p->area_len, (unsigned long long)p->area_bus);
	return 0;
}

/* The pair's allocators, at the first binding toward the peer: the bounce arena from this end's payload base, and
 * direct placement above the area. 0 or -ENOMEM. Node lock held. */
static int pair_make(struct rdmany_peer *p)
{
	struct rdmany_node *n = p->node;
	int rc;

	if (p->paired)
		return 0;
	if ((rc = alloc_init(&p->bounce, n->payload, p->area_len)))
		return rc;
	if (n->bounce_rotate)
		p->bounce.rotate = n->bounce_rotate;
	if ((rc = alloc_init(&p->direct, n->direct ? p->area_len : 0, n->direct ? n->window : 0))) {
		free(p->bounce.free);
		p->bounce.free = NULL;
		return rc;
	}
	spin_lock(&p->lock);            /* place() and rdmany_node_forget_region look at it under the peer's lock */
	p->paired = 1;
	spin_unlock(&p->lock);
	return 0;
}

/* Back the page of the table that holds index idx of this end, in its memory, and publish its bit in this end's
 * header in the peer's memory: the peer writes its slot there only once it has read the bit. A page backed is
 * zeroed first; anything found in it was written before its bit (counted, and lost, as it would be where the page
 * had no memory behind it). Node lock held. */
static void page_back(struct rdmany_peer *p, unsigned idx)
{
	unsigned page = idx >> (RDMANY_PAGE_LOG2 - RDMANY_SLOT_LOG2), w = page / 64;
	uint64_t bit = 1ull << (page % 64);
	uint8_t *mem = p->area + RDMANY_TABLE + (size_t)page * RDMANY_PAGE_SIZE;

	if (p->bm[w] & bit)
		return;
	for (size_t i = 0; i < RDMANY_PAGE_SIZE; i += 8)
		if (*(const uint64_t *)(const void *)(mem + i)) {
			p->st_early++;
			DBG("port %u: peer %u wrote into page %u of its table before this end backed it", p->node->port,
			    p->port, page);
			break;
		}
	memset(mem, 0, RDMANY_PAGE_SIZE);
	if (p->node->ops->rx_allow)
		p->node->ops->rx_allow(p->node->ep, mem, RDMANY_PAGE_SIZE, 0); /* the peer's writes land there from now on */
	p->bm[w] |= bit;
	p->st_pages++;
	rdmany_uc_store64(p->node->ep, p->win_uc + RDMANY_HDR_BITMAP + 8 * w, p->bm[w]);
}

/* Write this host's header into the peer's memory. fresh: the peer may hold
 * a header of another session there, so the magic is cleared first. A
 * refresh stores the same values again and never shows an invalid header. */
static void write_header(struct rdmany_peer *p, int fresh)
{
	struct rdmany_node *n = p->node;
	struct rdmany_link_ep *ep = n->ep;
	uint8_t *h = p->win_uc;
	if (fresh)
		rdmany_uc_store32(ep, h + RDMANY_HDR_MAGIC, 0);
	rdmany_uc_store32(ep, h + RDMANY_HDR_VERSION, n->hdr_version);
	rdmany_uc_store64(ep, h + RDMANY_HDR_SESSION, n->session);
	rdmany_uc_store32(ep, h + RDMANY_HDR_STATE, RDMANY_STATE_READY);
	rdmany_uc_store32(ep, h + RDMANY_HDR_OWNER_PORT, n->port);
	rdmany_uc_store32(ep, h + RDMANY_HDR_PEER_PORT, p->port);
	rdmany_uc_store32(ep, h + RDMANY_HDR_LAYOUT, n->hdr_layout);
	rdmany_uc_store32(ep, h + RDMANY_HDR_PAYLOAD, (uint32_t)(n->payload / RDMANY_PAGE_SIZE));
	/* the pages this end backed, every word: the peer's memory may hold words of an earlier header of this end
	 * (a window brought up again), and this end's memory those of the peer's earlier process (a restart) */
	for (unsigned w = 0; w < RDMANY_HDR_BITMAP_LEN / 8; w++)
		rdmany_uc_store64(ep, h + RDMANY_HDR_BITMAP + 8 * w, p->bm[w]);
	rdmany_uc_store32(ep, h + RDMANY_HDR_MAGIC, RDMANY_HDR_MAGIC_VALUE);
}

/* Does the peer's header in my memory say that the peer whose session is known is gone? Yes when the header is
 * void (session 0: backend_link.c voids it when its link sees that peer go or be replaced), when it says closed (an
 * orderly close), or when another session is being written there (no magic yet: a new process, or one that died
 * while writing it). No when the peer rewrites its header with the same session: write_header with fresh set
 * (peer_up, once its window is up again after a verdict of its own or a manager restart) clears the magic for a
 * moment and leaves the session and the ready state as they were. */
static int peer_header_gone(const struct rdmany_peer *p)
{
	const uint8_t *in = p->hdr;
	uint64_t s;

	if (!p->remote_session)
		return 0;
	s = rdmany_load64(in + RDMANY_HDR_SESSION);
	if (!s)
		return 1;
	if (s != p->remote_session)
		return rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE;
	return rdmany_load32(in + RDMANY_HDR_STATE) == RDMANY_STATE_CLOSED;
}

#ifdef RDMANY_TESTING
/* RDMANY_TEST_CLOSED_TRIGGER_OFF=1 (the suite's builds only): a closed header is not told to the back end, as before
 * (closed-next's run that must fail). */
static int test_closed_trigger_off(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, env_long("RDMANY_TEST_CLOSED_TRIGGER_OFF", 0) != 0, memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
}
#endif

/*
 * The peer's header in my memory reads closed, its magic intact: its process ended in order, or is ending. No process
 * says goodbye to its link at exit (the walk at exit stores CLOSED here and closes no link: node_detach), so the link
 * may hold that process's session until the next one's hello, and a binding made meanwhile had its one-sided entry
 * tied to that session, which the hello then ended: the next client's messages were served and its first one-sided
 * operation failed (stock rping -s -P). The back end is told (rdmany_rma_ops.peer_closed), once per closed header: the
 * entries of that session are refused, and those made until the next session take none. It reads the header again
 * under its own lock, since a hello taken after this read voids it. Node lock held.
 */
static void peer_closed_tell(struct rdmany_peer *p)
{
	const struct rdmany_rma_ops *ro = p->node->ops->rma;
	const uint8_t *in = p->hdr;
	uint64_t s;

	if (!ro || !ro->peer_closed || rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE)
		return;
	s = rdmany_load64(in + RDMANY_HDR_SESSION);
	if (!s || s == p->closed_told || rdmany_load32(in + RDMANY_HDR_STATE) != RDMANY_STATE_CLOSED ||
	    rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE)
		return;
#ifdef RDMANY_TESTING
	if (test_closed_trigger_off())
		return;
#endif
	/* (set before the op is known to have acted: when tb_lock refuses, this thread being inside the back end already,
	 * that header is not told again. Negligible: the next session's start adopts no entry of the departed one, and
	 * its hello refuses them all; Round 32, S5) */
	p->closed_told = s;
	ro->peer_closed(p->node->ep);
}

/* The peer known is gone: forget its session and count the restart now, not when a new header arrives (ISS-067).
 * Channels bound before die (their epoch is behind: chan_slow, chan_idle); the header that comes next is a first
 * sight, so a queue pair opened in between lives. The header of the session given up is voided in my memory (see
 * below), so that it is not learnt again. The window is checked again before anything is written through it: on a cable the link may already serve
 * a new process that has not registered its area yet, and what reached it would be dropped. Nothing is done when no
 * session is known: one loss is counted once. Node lock held. */
static void peer_forget(struct rdmany_peer *p, const char *why)
{
	if (!p->remote_session)
		return;
	peer_closed_tell(p);            /* a closed header, rather than a void one: the link's one-sided session too */
	DBG("port %u: peer %u is gone (%s): its session %016llx is given up", p->node->port, p->port, why,
	    (unsigned long long)p->remote_session);
	/* Its header in my memory is void from now on: a process that was killed leaves a header that reads
	 * as alive, and a queue pair opened after this must not take it for the peer's. Only if the header is
	 * still that session's, and in one step: a new process's header may be landing, and is not to be
	 * touched. A peer that lives on (its link bounced, the manager dropped its registration) writes its
	 * header again once its window is back, after this moment, and is then learnt as a first sight. */
	{
		uint64_t gone = p->remote_session;
		__atomic_compare_exchange_n((uint64_t *)(void *)(p->hdr + RDMANY_HDR_SESSION), &gone, 0, 0,
					    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
	}
	peer_set_session(p, 0);
	peer_next_epoch(p);
	if (p->state == P_UP)
		peer_set_state(p, P_REGISTERED);
}

/*
 * Is the peer's header, of session s, in this library's format: its version and its layout word (ring length,
 * channel slots) the ones this library writes? 1 yes. 0 no: the peer runs another release of the library, whose
 * outbound block this one would misread (and it this one's), so it is refused: its session is never learnt and no
 * channel comes up toward it. Said once per session, in one line that names both values of both words; the reason
 * is kept for the channels that die of it (rdmany_chan_refused). Read whole: version and layout are read after the
 * magic's second look, so they are of a header at least as new as the one whose magic was seen. Node lock held.
 */
static int peer_header_ours(struct rdmany_peer *p, uint64_t s, uint32_t version, uint32_t layout, uint32_t payload)
{
	struct rdmany_node *n = p->node;
	unsigned k = RDMANY_LAYOUT_K(layout);

	if (version == n->hdr_version && RDMANY_LAYOUT_SAME(layout, n->hdr_layout) && k > RDMANY_QPN_IDX_FIRST - 1 &&
	    k <= RDMANY_QPN_BITS_MAX) {
		/* the same format; its own k: the table it announces must be the one k gives, and fit this window */
		uint64_t base = (uint64_t)payload * RDMANY_PAGE_SIZE;
		if (base == RDMANY_TABLE + ((uint64_t)RDMANY_SLOT_SIZE << k) && base < n->window)
			return 1;
		if (p->refused_session != s) {
			p->refused_session = s;
			snprintf(p->refused_why, sizeof(p->refused_why), "its peer's header announces a payload base of "
				 "0x%llx for a table of 2^%u slots, which this end's window of 2^%u bytes cannot address",
				 (unsigned long long)base, k, n->window_log2);
			fprintf(stderr, "rdmany: port %u: the peer at port %u: %s; that peer is refused and no queue pair "
				"connects to it\n", n->port, p->port, p->refused_why);
		}
		return 0;
	}
	if (p->refused_session != s) {
		p->refused_session = s;
		if (version != n->hdr_version && layout != n->hdr_layout)
			snprintf(p->refused_why, sizeof(p->refused_why), "its peer runs another release of the library "
				 "(its header is version %u, layout 0x%08x; this library's is version %u, layout 0x%08x)",
				 version, layout, n->hdr_version, n->hdr_layout);
		else if (version != n->hdr_version)
			snprintf(p->refused_why, sizeof(p->refused_why), "its peer runs another release of the library "
				 "(its header is version %u; this library's is version %u)", version, n->hdr_version);
		else
			snprintf(p->refused_why, sizeof(p->refused_why), "its peer runs another release of the library "
				 "(its header's layout is 0x%08x; this library's is 0x%08x)", layout, n->hdr_layout);
		fprintf(stderr, "rdmany: port %u: the peer at port %u runs another release of the library: its header "
			"is version %u, layout 0x%08x, and this library's is version %u, layout 0x%08x; that peer is "
			"refused and no queue pair connects to it\n", n->port, p->port, version, layout, n->hdr_version,
			n->hdr_layout);
	}
	return 0;
}

/* The header in my memory now is one that was refused (peer_header_ours), and no session is known. Node lock held. */
static int peer_refused(const struct rdmany_peer *p)
{
	return p->refused_session && !p->remote_session &&
	       rdmany_load32(p->hdr + RDMANY_HDR_MAGIC) == RDMANY_HDR_MAGIC_VALUE &&
	       rdmany_load64(p->hdr + RDMANY_HDR_SESSION) == p->refused_session;
}

/* A look at the peer's header that learns nothing, for an open that has brought the window up: a peer of another
 * release is said at once, even by a process that makes no queue pair. Node lock held. */
static void peer_check_header(struct rdmany_peer *p)
{
	const uint8_t *in = p->hdr;

	if (rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE)
		return;
	uint64_t s = rdmany_load64(in + RDMANY_HDR_SESSION);
	if (!s || rdmany_load32(in + RDMANY_HDR_STATE) != RDMANY_STATE_READY || rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE)
		return;
	peer_header_ours(p, s, rdmany_load32(in + RDMANY_HDR_VERSION), rdmany_load32(in + RDMANY_HDR_LAYOUT),
			 rdmany_load32(in + RDMANY_HDR_PAYLOAD));
}

/* Learn or re-learn the peer's session from its header in my memory; give it up when the header says the peer is
 * gone. A header of another release is refused (peer_header_ours). Node lock held. */
static void peer_sync_session(struct rdmany_peer *p)
{
	const uint8_t *in = p->hdr;
	if (peer_header_gone(p)) {
		peer_forget(p, "its header is void or closed");
		return;
	}
	if (rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE)
		return;
	uint64_t s = rdmany_load64(in + RDMANY_HDR_SESSION);
	uint32_t state = rdmany_load32(in + RDMANY_HDR_STATE);
	if (!s || rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE)
		return;
	uint32_t version = rdmany_load32(in + RDMANY_HDR_VERSION), layout = rdmany_load32(in + RDMANY_HDR_LAYOUT);
	uint32_t payload = rdmany_load32(in + RDMANY_HDR_PAYLOAD);
	if (!p->remote_session) {
		if (state != RDMANY_STATE_READY) {
			peer_closed_tell(p);    /* the link's one-sided session, if it still holds that process's */
			return;         /* a closed header is a process that left, not a sight of the peer */
		}
		if (!peer_header_ours(p, s, version, layout, payload))
			return;         /* refused: its session is not learnt, so no channel comes up toward it */
		p->peer_k = RDMANY_LAYOUT_K(layout);
		p->peer_payload = (uint64_t)payload * RDMANY_PAGE_SIZE;
		/* First sight of the peer's header: its area is mapped now for sure.
		 * A header of mine written earlier may have gone nowhere (a window
		 * left installed toward an area the peer had not mapped yet, after
		 * a process that died without detaching): store it again. */
		peer_set_session(p, s);
		DBG("port %u: header of peer %u seen (session %016llx)", p->node->port, p->port, (unsigned long long)s);
		if (p->state == P_UP)
			write_header(p, 0);
	} else if (s != p->remote_session) {
		/* The peer restarted: its memory is new, my block there is gone. */
		DBG("port %u: peer %u restarted (session changed)", p->node->port, p->port);
		if (!peer_header_ours(p, s, version, layout, payload)) {
			/* with another release: the earlier process's channels die, and none comes up toward this one */
			peer_set_session(p, 0);
			peer_next_epoch(p);
			return;
		}
		p->peer_k = RDMANY_LAYOUT_K(layout);
		p->peer_payload = (uint64_t)payload * RDMANY_PAGE_SIZE;
		peer_set_session(p, s);
		peer_next_epoch(p);
		if (p->state == P_UP)
			write_header(p, 1);
	}
}

/* The manager's generation changed: it restarted, and with it every
 * registration and window is gone. Attach again; channels opened before are
 * dead. Node lock held. Returns 1 when a restart was seen. */
static int node_check_manager(struct rdmany_node *n)
{
	uint32_t gen = 0;
	if (ctl_rd(n, RDMANY_CTL_GENERATION, &gen) || gen == n->generation)
		return 0;
	DBG("port %u: the manager restarted (generation %08x -> %08x): registering again", n->port, n->generation, gen);
	n->generation = gen;
	__atomic_store_n(&n->mgr_epoch, n->mgr_epoch + 1, __ATOMIC_RELAXED);    /* read by chan_idle without the lock */
	ctl_wr(n, RDMANY_CTL_HOST_STATE, 1);
	for (unsigned k = 0; k < n->nslots; k++) {
		struct rdmany_peer *p = &n->peers[k];
		if (p->state < P_REGISTERED)
			continue;
		peer_set_state(p, P_REGISTERED);
		peer_set_session(p, 0);
		peer_register(p);
	}
	return 1;
}

/* Bring the window toward a peer up once the manager has installed it. */
static int peer_up(struct rdmany_peer *p, int force)
{
	struct rdmany_node *n = p->node;
	if (p->state == P_UP)
		return 0;
	if (p->state != P_REGISTERED)
		return -ENODEV;
	uint64_t now = now_ns();
	if (!force && now < p->next_ctl_ns)
		return -EAGAIN;
	p->next_ctl_ns = now + RDMANY_ATTACH_PERIOD_NS;
	uint32_t state = 0;
	node_check_manager(n);
	int rc = ctl_rd(n, RDMANY_CTL_PEER(p->slot, RDMANY_PEER_STATE), &state);
	if (rc)
		return rc;
	if (!(state & RDMANY_PS_REGISTERED) && !RDMANY_PS_REFUSAL(state)) {
		/* The manager lost the registration (it restarted, or the link bounced). */
		if ((rc = peer_register(p)))
			return rc;
		return -EAGAIN;
	}
	if (!(state & RDMANY_PS_WINDOW))
		return -EAGAIN;
	uint64_t base = RDMANY_WINDOW_OFFSET(p->slot, n->window_log2);
	if (!p->win_uc) {
		p->win_uc = n->ops->map_uc(n->ep, base, RDMANY_BLOCK_SIZE);
		if (!p->win_uc)
			return -EIO;
	}
	write_header(p, 1);
	peer_set_state(p, P_UP);
	DBG("port %u: window toward port %u is up", n->port, p->port);
	return 0;
}

/* The peer's table (uncached: slots take single stores) and its payload (write-combining), as its header last
 * learnt says (peer_k, peer_payload): mapped at the first need, again when a restarted peer announces another
 * size. 0 or -EIO. Node lock held, the window up. */
static int peer_map_layout(struct rdmany_peer *p)
{
	struct rdmany_node *n = p->node;
	uint64_t base = RDMANY_WINDOW_OFFSET(p->slot, n->window_log2);
	size_t tab = (size_t)RDMANY_SLOT_SIZE << p->peer_k;

	if (p->win_tab && p->win_tab_len == tab && p->win_wc_len == n->window - p->peer_payload)
		return 0;
	if (p->win_tab)
		n->ops->unmap(n->ep, p->win_tab, p->win_tab_len);
	if (p->win_wc)
		n->ops->unmap(n->ep, p->win_wc, p->win_wc_len);
	p->win_wc = NULL;
	p->win_tab_len = tab;
	p->win_tab = n->ops->map_uc(n->ep, base + RDMANY_TABLE, tab);
	p->win_wc_len = (size_t)(n->window - p->peer_payload);
	if (p->win_tab)
		p->win_wc = n->ops->map_wc(n->ep, base + p->peer_payload, p->win_wc_len);
	if (!p->win_wc) {
		if (p->win_tab)
			n->ops->unmap(n->ep, p->win_tab, p->win_tab_len);
		p->win_tab = NULL;
		fprintf(stderr, "rdmany: port %u: the window toward port %u could not be mapped for its table of 2^%u "
			"slots\n", n->port, p->port, p->peer_k);
		return -EIO;
	}
	return 0;
}

/* ---- node ----------------------------------------------------------------- */

static void node_track(struct rdmany_node *n, int add);

static uint64_t random_session(void)
{
	uint64_t s = 0;
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		if (read(fd, &s, sizeof(s)) != (ssize_t)sizeof(s))
			s = 0;
		close(fd);
	}
	if (!s)
		s = now_ns() ^ ((uint64_t)getpid() << 32) ^ 0x9E3779B97F4A7C15ull;
	return s ? s : 1;
}

/* Tests only: RDMANY_TEST_HDR_VERSION=<port>:<n> and RDMANY_TEST_HDR_LAYOUT=<port>:<word> make the library at
 * that port write and accept that header word, as another release of the library would. */
static void test_hdr_word(const char *name, uint32_t port, uint32_t *word)
{
	const char *v = getenv(name);
	char *end;

	if (!v || !*v)
		return;
	unsigned long at = strtoul(v, &end, 0);
	if (*end == ':' && at == port)
		*word = (uint32_t)strtoul(end + 1, NULL, 0);
}

/* A pair's area: the header page, the table, then the bounce arena of 2^bounce_log2 bytes where the back end chooses
 * bus addresses (the whole window range is the area's in bus space, so any length goes); elsewhere one aligned
 * power of two that holds the header page, the table and at least 64 KiB of arena. With direct placement the
 * area leaves a quarter of the window at least to caller memory. 0, or -EPROTO with a line. */
static int area_size(struct rdmany_node *n)
{
	uint64_t limit = n->direct ? n->window - n->window / 4 : n->window;     /* direct placement keeps a quarter */

	if (n->bounce_log2 < 14)
		n->bounce_log2 = 14;
	if (n->ep->info.caps & RDMANY_CAP_CHOOSE_BUS) {
		while (n->bounce_log2 > 14 && n->payload + (1ull << n->bounce_log2) > limit)
			n->bounce_log2--;
		n->area_len = (size_t)(n->payload + (1ull << n->bounce_log2));
	} else {
		while ((1ull << n->bounce_log2) < n->payload + 65536)
			n->bounce_log2++;
		n->area_len = (size_t)1 << n->bounce_log2;
	}
	if (n->area_len > limit) {
		fprintf(stderr, "rdmany: port %u: a window of 2^%u bytes cannot hold a table of 2^%u slots and a bounce "
			"arena\n", n->port, n->window_log2, n->qpn_bits);
		return -EPROTO;
	}
	return 0;
}

/* k, the index width of this endpoint's queue pair numbers: the table of 2^k slots of 2 KiB that a peer writes here
 * takes at most a quarter of the window (12 at 32 MiB, 16 from 512 MiB), so that the bounce arena and direct
 * placement keep what they had. On a link served in software (the cables: memory written
 * by this process, touched only where written) and on a back end that maps memory page by page at chosen bus
 * addresses, up to RDMANY_QPN_BITS_MAX; elsewhere the area is one allocation, and k stays small (6: 62 slots, 128 KiB).
 * RDMANY_TEST_QPN_INDEX_BITS, tests only, sets a smaller k (an index space a test can exhaust). */
static unsigned qpn_bits_for(const struct rdmany_node *n)
{
	uint32_t caps = n->ep->info.caps;
	unsigned kmax = (caps & RDMANY_CAP_PROGRESS) || ((caps & RDMANY_CAP_CHOOSE_BUS) && (caps & RDMANY_CAP_MAP_USER))
			? RDMANY_QPN_BITS_MAX : 6;
	unsigned k = kmax;
	long t = env_long("RDMANY_TEST_QPN_INDEX_BITS", 0);

	while (k > RDMANY_QPN_IDX_FIRST && ((uint64_t)RDMANY_SLOT_SIZE << k) > n->window / 4)
		k--;
	if (t > RDMANY_QPN_IDX_FIRST && (unsigned)t < k)
		k = (unsigned)t;
	return k;
}

int rdmany_node_open(const struct rdmany_backend_ops *ops, const char *spec, struct rdmany_node **out)
{
	struct rdmany_node *n = calloc(1, sizeof(*n));
	uint32_t v = 0;
	int rc;

	if (!n)
		return -ENOMEM;
	n->ops = ops;
	pthread_mutex_init(&n->lock, NULL);
	if ((rc = ops->open(spec, &n->ep)))
		goto fail;
	n->rx_clears = ops->rx_clears ? ops->rx_clears(n->ep) : NULL;
#ifdef RDMANY_TESTING
	n->test_consume_nap_ms = env_long("RDMANY_TEST_CONSUME_NAP_MS", 0);
	n->test_send_nap_ms = env_long("RDMANY_TEST_SEND_NAP_MS", 0);
	n->test_look_nap_ms = env_long("RDMANY_TEST_LOOK_NAP_MS", 0);
	n->test_place_any = env_long("RDMANY_TEST_PLACE_ANY_SESSION", 0) != 0;
#endif
	if ((rc = ctl_rd(n, RDMANY_CTL_MAGIC, &v)))
		goto fail;
	if (v != RDMANY_CTL_MAGIC_VALUE) {
		fprintf(stderr, "rdmany: %s: no control page (read 0x%08x): is the manager serving this port?\n",
			n->ep->info.spec, v);
		rc = -ENODEV;
		goto fail;
	}
	if ((rc = ctl_rd(n, RDMANY_CTL_VERSION, &v)))
		goto fail;
	if ((v >> 16) != (RDMANY_CTL_VERSION_VALUE >> 16)) {
		fprintf(stderr, "rdmany: control page version 0x%08x not supported\n", v);
		rc = -EPROTO;
		goto fail;
	}
	if ((rc = ctl_rd(n, RDMANY_CTL_PORT, &v)))
		goto fail;
	n->port = v & 0xFF;
	n->cable_id = (v >> 8) & 0xFF;
	if ((rc = ctl_rd(n, RDMANY_CTL_GENERATION, &n->generation)) || (rc = ctl_rd(n, RDMANY_CTL_LINK, &n->link)) ||
	    (rc = ctl_rd(n, RDMANY_CTL_LAYOUT, &v)))
		goto fail;
	n->window_log2 = v & 0xFF;
	unsigned nslots = (v >> 8) & 0xFF;
	if (n->window_log2 < 16 || n->window_log2 > 31 || nslots > RDMANY_CTL_MAX_SLOTS || ((v >> 16) & 0xFF) != 14) {
		fprintf(stderr, "rdmany: control page layout 0x%08x not supported (window 2^16 to 2^31, at most %u peer "
			"slots, a block of 2^14)\n", v, (unsigned)RDMANY_CTL_MAX_SLOTS);
		rc = -EPROTO;
		goto fail;
	}
	n->window = 1ull << n->window_log2;
	if (n->ep->info.bar_size < (uint64_t)(nslots + 1) * n->window) {
		fprintf(stderr, "rdmany: BAR of %llu bytes is smaller than %u windows of %llu\n",
			(unsigned long long)n->ep->info.bar_size, nslots + 1, (unsigned long long)n->window);
		rc = -EPROTO;
		goto fail;
	}
	/* one peer record per slot announced, and only those: the loops over nslots never see a slot without one */
	if (!(n->peers = calloc(nslots ? nslots : 1, sizeof(*n->peers)))) {
		rc = -ENOMEM;
		goto fail;
	}
	n->nslots = nslots;
	n->session = random_session();
	/* The generations of this process's slots start at random, not at 1: the slot of an earlier process at the same
	 * place (a peer's memory that outlived it, a slot left open by a process that died) never names, as its echo, a
	 * generation this process is likely to give a slot of its own (chan_slow) */
	n->chan_gen = (uint32_t)random_session();
	n->bus_base = (uint64_t)strtoull(getenv("RDMANY_BUS_BASE") ? getenv("RDMANY_BUS_BASE") : "0", NULL, 0);
	if (!n->bus_base)
		n->bus_base = RDMANY_BUS_BASE_DEFAULT;
	n->direct = (n->ep->info.caps & RDMANY_CAP_MAP_USER) && (n->ep->info.caps & RDMANY_CAP_CHOOSE_BUS) &&
		    env_long("RDMANY_DIRECT", 1);
	/* the bounce arena's span: a quarter of the window, at most 8 MiB, unless RDMANY_BOUNCE_LOG2 says (sized
	 * against the header page and the table below, once k is known) */
	n->bounce_log2 = (unsigned)env_long("RDMANY_BOUNCE_LOG2", n->window_log2 - 2 < 23 ? n->window_log2 - 2 : 23);
	n->connect_timeout_ms = (unsigned)env_long("RDMANY_CONNECT_TIMEOUT_MS", rdmany_connect_timeout_default_ms);
	n->hdr_version = RDMANY_HDR_VERSION_VALUE;
	test_hdr_word("RDMANY_TEST_HDR_VERSION", n->port, &n->hdr_version);
	n->no_page_wait = env_long("RDMANY_TEST_NO_PAGE_WAIT", 0) != 0;
	n->slow_check_ms = env_long("RDMANY_SLOW_CHECK_MS", RDMANY_SLOW_PERIOD_MS);
	/* RDMANY_LAZY_CREDITS=1: the credit of a posted receive is stored at the
	 * next send or poll on the channel instead of at once, so that a caller
	 * that posts a receive and then sends (JACCL's order) puts its message
	 * on the wire before the credit. */
	n->lazy_credits = env_long("RDMANY_LAZY_CREDITS", 0) != 0;
	/* RDMANY_EAGER=N: up to N credits per channel are issued before the
	 * application posts the receives, at the size of its last receive, so
	 * that a peer never waits for a credit to cross (docs, section 6.2).
	 * Off by default through the card. On (2) by default over a link
	 * served in software (RDMANY_CAP_PROGRESS, the cable backends): a credit
	 * stored there leaves only at this host's next call into the library
	 * or with the helper thread's next period, so a peer waits far longer
	 * for it than a flight time (MLX generation on two Macs: 74 tokens/s
	 * without, 111 with). RDMANY_EAGER=0 gives the base behaviour. */
	n->eager = (unsigned)env_long("RDMANY_EAGER", (n->ep->info.caps & RDMANY_CAP_PROGRESS) ? 2 : 0);
	if (n->eager > 8)
		n->eager = 8;
	/* RDMANY_EAGER_MAX_BYTES: no eager credit for receives larger than this (0: no limit). An eager
	 * credit points into the bounce arena, so a message sent into it is copied once more at the receiver
	 * and never lands in the buffer the application posted; for a large message that costs more than the
	 * credit's flight saves (1 MiB: +5 %, 16 MiB: +10 % over a cable). Over a link served in software
	 * the default is 64 KiB: what a model exchanges per generated token is 4 to 16 KiB and stays eager. */
	n->eager_bytes = (size_t)env_long("RDMANY_EAGER_MAX_BYTES", (n->ep->info.caps & RDMANY_CAP_PROGRESS) ? 65536 : 0);
	/* RDMANY_EAGER_PAIR_BYTES: the bytes all the channels toward one peer may hold in eager credits together
	 * (default: a quarter of the bounce arena, set once the area is sized) */
	n->eager_pair = (uint64_t)env_long("RDMANY_EAGER_PAIR_BYTES", 0);
	n->prof = env_long("RDMANY_PROF", 0) != 0;
	/* Where successive bounce extents go. Reusing the lowest free address
	 * makes every message land in memory the receiving core has just read:
	 * on Apple Silicon that costs 2.8 us per 16 KiB message one way (13.0
	 * against 10.2 us, perf note of 2026-11-27). Backends that say so
	 * (RDMANY_CAP_ROTATE_RX) get extents that walk the whole arena (next fit).
	 * RDMANY_BOUNCE_ROTATE=BYTES: walk the first BYTES; 0: lowest address. */
	long rotate = env_long("RDMANY_BOUNCE_ROTATE", (n->ep->info.caps & RDMANY_CAP_ROTATE_RX) ? -1 : 0);
	n->bounce_rotate = rotate < 0 ? UINT64_MAX : (uint64_t)rotate;
	{
		const char *q = getenv("RDMANY_QOS");
		n->qos = !q || !*q ? 0 : !strcmp(q, "interactive") ? 1 : !strcmp(q, "initiated") ? 2
			 : !strcmp(q, "background") ? 3 : 0;
	}
	n->qpn_bits = qpn_bits_for(n);
	n->payload = RDMANY_TABLE + ((uint64_t)RDMANY_SLOT_SIZE << n->qpn_bits);
	n->hdr_layout = RDMANY_LAYOUT(RDMANY_RING_LEN, n->qpn_bits);
	test_hdr_word("RDMANY_TEST_HDR_LAYOUT", n->port, &n->hdr_layout);
	if ((rc = area_size(n)))
		goto fail;
	size_t bounce_max = n->area_len - n->payload;
	if (!n->eager_pair)
		n->eager_pair = bounce_max / 4;
	size_t direct_max = n->direct ? (size_t)(n->window - n->area_len) : 0;
	n->max_msg = bounce_max > direct_max ? bounce_max : direct_max;
	if (n->max_msg > RDMANY_MSG_MAX)
		n->max_msg = RDMANY_MSG_MAX;

	if ((rc = ctl_wr(n, RDMANY_CTL_HOST_STATE, 1)))
		goto fail;
	node_track(n, 1);
	for (unsigned k = 0; k < n->nslots; k++) {
		struct rdmany_peer *p = &n->peers[k];
		p->node = n;
		p->slot = k;
		atomic_flag_clear(&p->lock);
		if ((rc = ctl_rd(n, RDMANY_CTL_PEER(k, RDMANY_PEER_PORT), &p->port)))
			goto fail;
		if (p->port == RDMANY_PEER_NONE)
			continue;
		if ((rc = peer_setup(p)))
			goto fail;
	}
	/* A window that is already installed (the peer was there first, or this
	 * process replaces an earlier one): bring it up now, so that the peer sees
	 * this session's header at once and gives up channels of the earlier one.
	 * On the card the manager knows the peer at once. On a link served in
	 * software (RDMANY_CAP_PROGRESS: the cable backends) the peer is present and
	 * registered only once it has answered this end's hello, a round trip
	 * still under way a few microseconds after the link was opened (ISS-067):
	 * there a look that finds it not there yet is made again for a bounded
	 * time, RDMANY_OPEN_WAIT_US (default 5000, in steps of 250 us; 0: one
	 * look). The peer's helper thread answers within its period (1 ms by
	 * default). This only narrows the race: the survivor of a restart learns
	 * it from its own link too (backend_link.c, lb_void_header).
	 * RDMANY_TEST_NO_OPEN_BRINGUP=1, tests only: no bring-up here at all, as
	 * when the peer's answer comes too late. */
	long wait_us = (n->ep->info.caps & RDMANY_CAP_PROGRESS) ? env_long("RDMANY_OPEN_WAIT_US", 5000) : 0;
	int bringup = env_long("RDMANY_TEST_NO_OPEN_BRINGUP", 0) == 0;
	for (unsigned k = 0; bringup && k < n->nslots; k++) {
		struct rdmany_peer *p = &n->peers[k];
		uint64_t not_there_until = wait_us > 0 ? now_ns() + (uint64_t)wait_us * 1000ull : 0;
		for (int tries = 0; p->state == P_REGISTERED && tries < 20;) {
			if ((rc = ctl_rd(n, RDMANY_CTL_PEER(k, RDMANY_PEER_STATE), &v)))
				goto fail;
			if (!(v & RDMANY_PS_PRESENT) || !(v & RDMANY_PS_PEER_REGISTERED)) {
				if (now_ns() >= not_there_until)
					break;
				struct timespec nap = { 0, 250000 };
				nanosleep(&nap, NULL);
				continue;
			}
			if (v & RDMANY_PS_WINDOW) {
				/* the peer was here first: its header may be in this end's memory already, and a peer
				 * of another release is said now, queue pair or not (what arrived applied first, outside
				 * the node lock as the channels do) */
				rdmany_progress(n->ep, 0);
				pthread_mutex_lock(&n->lock);
				if (!peer_up(p, 1))
					peer_check_header(p);
				pthread_mutex_unlock(&n->lock);
				break;
			}
			struct timespec nap = { 0, 5000000 };
			nanosleep(&nap, NULL);
			tries++;
		}
	}
	DBG("port %u on %s (%s): window 2^%u, %u slots, session %016llx, direct=%d, max message %zu",
	    n->port, n->ep->info.spec, ops->name, n->window_log2, n->nslots, (unsigned long long)n->session,
	    n->direct, n->max_msg);
	*out = n;
	return 0;
fail:
	rdmany_node_close(n);
	return rc;
}

/* Every open node, however many a process opens: a node left off this list would never be detached at exit, and the
 * windows aimed at its memory would stay installed (a table of 16 did that past its sixteenth node, silently). */
static struct rdmany_node *g_nodes;
static pthread_mutex_t g_nodes_lock = PTHREAD_MUTEX_INITIALIZER;

/* Tell the peers, then the manager, that this endpoint leaves: before any
 * memory goes away, and also when the process exits without closing. A
 * registration left behind keeps a window aimed at memory that is no longer
 * mapped. */
/* The closing statistics of each pair (RDMANY_DEBUG, RDMANY_PROF): what its memory came to, so that a bench can
 * tell whether giving idle pages and arena back would be worth a protocol. */
static void pair_report(struct rdmany_node *n)
{
	if (!n->prof && !debug_on())
		return;
	/* at exit, standard error only if its lock is free now: another thread may hold it in a write that waits */
	if (rdmany_at_exit && ftrylockfile(stderr))
		return;
	for (unsigned k = 0; k < n->nslots; k++) {
		struct rdmany_peer *p = &n->peers[k];
		unsigned pages = (1u << n->qpn_bits) >> (RDMANY_PAGE_LOG2 - RDMANY_SLOT_LOG2), backed = 0;
		if (!p->paired)
			continue;
		for (unsigned w = 0; w < RDMANY_HDR_BITMAP_LEN / 8; w++)
			backed += (unsigned)__builtin_popcountll(p->bm[w]);
		fprintf(stderr, "rdmany-pair port=%u peer=%u: table pages_backed=%u of %u (%u KiB) early_writes=%u; bounce "
			"arena=%llu KiB reached=%llu KiB; eager held_max=%llu KiB budget=%llu KiB\n", n->port, p->port,
			backed, pages ? pages : 1, backed * (RDMANY_PAGE_SIZE >> 10), p->st_early,
			(unsigned long long)((p->area_len - n->payload) >> 10), (unsigned long long)(p->st_bounce_hwm >> 10),
			(unsigned long long)(p->st_eager_max >> 10), (unsigned long long)(n->eager_pair >> 10));
	}
	if (rdmany_at_exit)
		funlockfile(stderr);
}

static void node_detach(struct rdmany_node *n)
{
	if (!n->ep || n->detached)
		return;
	n->detached = 1;
	pair_report(n);
	for (unsigned k = 0; k < n->nslots; k++) {
		struct rdmany_peer *p = &n->peers[k];
		if (p->state == P_UP)
			rdmany_uc_store32(n->ep, p->win_uc + RDMANY_HDR_STATE, RDMANY_STATE_CLOSED);
	}
	for (unsigned k = 0; k < n->nslots; k++)
		if (n->peers[k].state >= P_REGISTERED)
			ctl_wr(n, RDMANY_CTL_PEER(k, RDMANY_PEER_RX_CTRL), 0);
	ctl_wr(n, RDMANY_CTL_HOST_STATE, 0);
}

static void prof_report(struct rdmany_chan *c);

/* A lock taken at exit: tried for at most about 100 ms, since exit() may come from a thread that holds it (from a
 * signal handler, say). 1 held, 0 not. */
static int lock_at_exit(pthread_mutex_t *m)
{
	struct timespec nap = { 0, 1000000 };

	for (int i = 0; i < 100; i++) {
		if (!pthread_mutex_trylock(m))
			return 1;
		nanosleep(&nap, NULL);
	}
	return 0;
}

/* Other threads may still run at exit (the links' helpers, application threads that close devices or channels, and
 * an application thread that is in the middle of its own calls while another calls exit(): a signal thread does, as
 * rdmany_perf's). The list of nodes is walked under its lock, so that no node is freed under the walk (rdmany_node_close
 * takes its node off the list first, under that lock), and each node is detached under the node's lock, so that no
 * channel is freed under its report (rdmany_chan_close takes it off its peer under that lock before it frees anything)
 * and no peer's state changes under node_detach's look at it (peer_forget, peer_up: under that lock). Without a lock
 * (lock_at_exit) the nodes are still detached, which matters more than the race, and the profiles are not
 * reported.
 *
 * Only in the process that opened them. A child made by fork, without exec, inherits this handler and the list, and
 * its nodes are its parent's: their windows, rings and control registers are the parent's mappings, shared. Detaching
 * them there stored CLOSED into each peer's window and wrote the control registers, so a child that exited closed its
 * parent's links. Each node holds the process that opened it (node_track), and the walk passes over the others; a
 * process that opened none (g_nodes_pid is another's) returns at once, without a lock. */
static pid_t g_nodes_pid;       /* the last process that opened a node (node_track) */

#ifdef RDMANY_TESTING
/* RDMANY_TEST_EXIT_ANY_PID=1 (the suite's builds only): the walk detaches every node it finds, whichever process opened
 * it, as before the fork guard: fork-child-exit's run that must fail */
static int exit_any_pid(void)
{
	const char *v = getenv("RDMANY_TEST_EXIT_ANY_PID");

	return v && *v && atoi(v) != 0;
}
#endif

__thread int rdmany_at_exit;      /* rdmany/backend.h */

static void nodes_detach_at_exit(void)
{
	pid_t me = getpid();
	int any = 0;

#ifdef RDMANY_TESTING
	any = exit_any_pid();
#endif
	if (!any && __atomic_load_n(&g_nodes_pid, __ATOMIC_RELAXED) != me)
		return;
	/* from here on this thread's calls into the back ends never block (backend.h) */
	rdmany_at_exit = 1;
	int listed = lock_at_exit(&g_nodes_lock);

	for (struct rdmany_node *n = g_nodes; n; n = n->next_open) {
		if (!any && n->pid != me)
			continue;
		int held = lock_at_exit(&n->lock);
		/* channels the application never closed: their profile is due now (standard error only if its lock is free
		 * now: another thread may hold it in a write that waits) */
		if (n->prof && held && !ftrylockfile(stderr)) {
			for (unsigned k = 0; k < n->nslots; k++)
				for (struct rdmany_chan *c = n->peers[k].chans; c; c = c->next_on_peer)
					prof_report(c);
			funlockfile(stderr);
		}
		node_detach(n);
		if (held)
			pthread_mutex_unlock(&n->lock);
	}
	if (listed)
		pthread_mutex_unlock(&g_nodes_lock);
	rdmany_at_exit = 0;                /* an application's own handler that runs after this one takes the usual paths */
}

static void node_track(struct rdmany_node *n, int add)
{
	static int registered;
	pthread_mutex_lock(&g_nodes_lock);
	if (add && !registered) {
		registered = 1;
		atexit(nodes_detach_at_exit);
	}
	if (add) {
		n->pid = getpid();
		__atomic_store_n(&g_nodes_pid, n->pid, __ATOMIC_RELAXED);
		n->next_open = g_nodes;
		g_nodes = n;
	} else {
		for (struct rdmany_node **pp = &g_nodes; *pp; pp = &(*pp)->next_open)
			if (*pp == n) {
				*pp = n->next_open;
				break;
			}
	}
	pthread_mutex_unlock(&g_nodes_lock);
}

#ifdef RDMANY_TESTING
/* RDMANY_TEST_KEEP_FREED=1 (the suite's builds only): a node closed (rdmany_node_close) and a queue pair destroyed
 * (verbs_front.c, ibv_destroy_qp) are marked and their structs kept, not freed, so that a walk which still reaches one finds
 * the mark, says so and lets it be (verbs_front.c, test_walk_dead) instead of reading freed memory: what a must-fail run
 * needs to fail the same way every time, whatever the allocator does with freed memory. */
int rdmany_test_keep_freed(void)
{
	static _Atomic int v = -1;

	if (atomic_load_explicit(&v, memory_order_relaxed) < 0)
		atomic_store_explicit(&v, getenv("RDMANY_TEST_KEEP_FREED") && atoi(getenv("RDMANY_TEST_KEEP_FREED")),
				      memory_order_relaxed);
	return atomic_load_explicit(&v, memory_order_relaxed);
}

/* 1 when the channel's node was closed (RDMANY_TEST_KEEP_FREED=1 keeps its struct and its mark) */
int rdmany_chan_test_node_closed(const struct rdmany_chan *c)
{
	return c->node && __atomic_load_n(&c->node->test_closed, __ATOMIC_ACQUIRE);
}
#endif

void rdmany_node_close(struct rdmany_node *n)
{
	if (!n)
		return;
#ifdef RDMANY_TESTING
	int keep = rdmany_test_keep_freed();

	if (keep)
		__atomic_store_n(&n->test_closed, 1, __ATOMIC_RELEASE);
#endif
	node_track(n, 0);
	if (n->ep) {
		node_detach(n);
		for (unsigned k = 0; k < n->nslots; k++) {
			struct rdmany_peer *p = &n->peers[k];
			if (p->win_uc)
				n->ops->unmap(n->ep, p->win_uc, RDMANY_BLOCK_SIZE);
			if (p->win_tab)
				n->ops->unmap(n->ep, p->win_tab, p->win_tab_len);
			if (p->win_wc)
				n->ops->unmap(n->ep, p->win_wc, p->win_wc_len);
			for (unsigned r = 0; r < p->nregions; r++)
				if (p->regions[r].off >= 0)
					n->ops->rx_unmap_user(n->ep, p->regions[r].va, p->regions[r].len,
							      p->area_bus + (uint64_t)p->regions[r].off);
			if (p->area)
				n->ops->rx_free(n->ep, p->area, p->area_len, p->area_bus);
			free(p->bounce.free);
			free(p->direct.free);
		}
		n->ops->close(n->ep);
	}
	pthread_mutex_destroy(&n->lock);
	free(n->peers);
	n->peers = NULL;
#ifdef RDMANY_TESTING
	if (keep)
		return;         /* its struct and its mark stay (rdmany_test_keep_freed) */
#endif
	free(n);
}

void rdmany_node_get_info(const struct rdmany_node *n, struct rdmany_node_info *info)
{
	memset(info, 0, sizeof(*info));
	info->port = n->port;
	info->cable_id = n->cable_id;
	info->link = n->link;
	info->window_log2 = n->window_log2;
	info->slots = n->nslots;
	info->caps = n->ep->info.caps;
	info->direct = n->direct;
	info->max_msg = n->max_msg;
	info->qpn_bits = n->qpn_bits;
	info->backend = n->ops->name;
	memcpy(info->spec, n->ep->info.spec, sizeof(info->spec));
}

/* ---- direct regions --------------------------------------------------------- */

/* Window offset of a caller region for this peer, mapping it at first use.
 * Returns -1 when the region cannot be written in place. Peer lock held. */
static int64_t region_offset(struct rdmany_peer *p, void *va, size_t len)
{
	struct rdmany_node *n = p->node;
	size_t page = n->ep->info.dma_page;

	for (unsigned i = 0; i < p->nregions; i++)
		if (!p->regions[i].dying && p->regions[i].va == va && p->regions[i].len == len)
			return p->regions[i].off;
	if (((uintptr_t)va & (page - 1)) || (len & (page - 1)) || !len || p->nregions == RDMANY_MAX_REGIONS)
		return -1;
	struct rdmany_region *r = &p->regions[p->nregions++];
	r->va = va;
	r->len = len;
	r->refs = 0;
	r->dying = 0;
	r->off = alloc_get(&p->direct, len);
	if (r->off >= 0 && n->ops->rx_map_user(n->ep, va, len, p->area_bus + (uint64_t)r->off)) {
		alloc_put(&p->direct, (uint64_t)r->off, len);
		r->off = -1;
	}
	DBG("port %u: region %p+%zu for peer %u: %s", n->port, va, len, p->port,
	    r->off >= 0 ? "mapped in place" : "bounce");
	return r->off;
}

void rdmany_node_tx_inplace_begin(struct rdmany_node *n, void *va, size_t len)
{
	if (n->ops->mem_note)
		n->ops->mem_note(n->ep, va, len, 1);
}

uint64_t rdmany_node_tx_inplace_end(struct rdmany_node *n)
{
	return n->ops->tx_mark ? n->ops->tx_mark(n->ep) : 0;
}

int rdmany_node_dgram_send(struct rdmany_node *n, const struct rdmany_dgram *h, const struct rdmany_seg *seg, int nseg)
{
	if (!(n->ep->info.caps & RDMANY_CAP_DGRAM) || !n->ops->dgram_send)
		return -EOPNOTSUPP;
	return n->ops->dgram_send(n->ep, h, seg, nseg);
}

int rdmany_node_dgram_state(struct rdmany_node *n)
{
	if (!(n->ep->info.caps & RDMANY_CAP_DGRAM) || !n->ops->dgram_state)
		return RDMANY_DGS_DEAD;
	return n->ops->dgram_state(n->ep);
}

struct rdmany_link_ep *rdmany_node_ep(const struct rdmany_node *n)
{
	return n->ep;
}

void rdmany_node_commit(struct rdmany_node *n)
{
	rdmany_progress(n->ep, 1);
}

int rdmany_node_tx_done(struct rdmany_node *n, uint64_t mark)
{
	return n->ops->tx_done ? n->ops->tx_done(n->ep, mark) : 1;
}

void rdmany_node_forget_region(struct rdmany_node *n, void *va, size_t len)
{
	if (n->ops->mem_note)
		n->ops->mem_note(n->ep, va, len, 0);
	for (unsigned k = 0; k < n->nslots; k++) {
		struct rdmany_peer *p = &n->peers[k];
		if (__atomic_load_n(&p->state, __ATOMIC_RELAXED) < P_REGISTERED)       /* no node lock here */
			continue;
		spin_lock(&p->lock);
		for (unsigned i = 0; i < p->nregions; i++) {
			struct rdmany_region *r = &p->regions[i];
			if (r->dying || r->va != va || r->len != len)
				continue;
			if (r->off >= 0) {
				n->ops->rx_unmap_user(n->ep, va, len, p->area_bus + (uint64_t)r->off);
				if (r->refs) {
					/* receives placed in it may have credits out (they die: rdmany_chan_forget_recv): its window
					 * range stays theirs until they complete (region_unref), so that a region mapped next never
					 * takes a message the peer sends on one of those credits */
					r->dying = 1;
					break;
				}
				alloc_put(&p->direct, (uint64_t)r->off, len);
			}
			*r = p->regions[--p->nregions];
			break;
		}
		spin_unlock(&p->lock);
	}
}

/* ---- channels ----------------------------------------------------------------- */

/* The region record whose window range holds offset off, dying or not; NULL. The peer's lock held. */
static struct rdmany_region *region_of_off(struct rdmany_peer *p, uint64_t off)
{
	for (unsigned i = 0; i < p->nregions; i++) {
		struct rdmany_region *r = &p->regions[i];
		if (r->off >= 0 && off >= (uint64_t)r->off && off - (uint64_t)r->off < r->len)
			return r;
	}
	return NULL;
}

/* A receive placed at window offset off is done: its region's reference goes, and a deregistered region whose last
 * receive that was gives its window range back. The peer's lock held. */
static void region_unref(struct rdmany_peer *p, uint64_t off)
{
	struct rdmany_region *r = region_of_off(p, off);

	if (!r || !r->refs)
		return;
	if (--r->refs || !r->dying)
		return;
	alloc_put(&p->direct, (uint64_t)r->off, r->len);
	*r = p->regions[--p->nregions];
}

/* Without the node lock: a slot set up at the node's open never goes back to P_NONE. */
static struct rdmany_peer *find_peer(struct rdmany_node *n, uint32_t port)
{
	for (unsigned k = 0; k < n->nslots; k++)
		if (__atomic_load_n(&n->peers[k].state, __ATOMIC_RELAXED) != P_NONE && n->peers[k].port == port)
			return &n->peers[k];
	return NULL;
}

/* The place of a receive's direct placement closes: the peer may write it no more (backend.h, rx_close). */
static void place_close(struct rdmany_chan *c, struct rdmany_rq_entry *e)
{
	if (e->xh) {
		if (c->node->ops->rx_close)
			c->node->ops->rx_close(c->node->ep, e->xh);
		e->xh = 0;
	}
}

static int chan_area_cleared(const struct rdmany_chan *c);

/* The messages that have arrived whole on a channel that dies now: each record stored after its payload and a fence
 * (under stage R2 its unit checked whole and applied in sequence), its sequence the next, read twice alike, within the
 * credits advertised. What InfiniBand would have completed at its arrival. None when the channel never came up or its
 * area was cleared since (a new process of the peer's). A channel not up only because it had not looked since its
 * peer took it counts as up: the peer's slot of its numbers, open or closed, of the generation it echoes, and echoing
 * its own (the pair was complete; its next look would have brought it up: a passive end between two helper passes
 * whose peer sent and left at once). */
static uint64_t chan_arrived(struct rdmany_chan *c)
{
	uint64_t n = c->rq_done;

	/* A channel of a shared receive queue takes nothing after its death: its queue pair's LAST_WQE_REACHED, which a
	 * consumer destroys the queue pair on (UCX's rc_verbs), is said at its entry into the error state, and every
	 * completion of the queue pair must precede it (rv-srq-drain-lastwqe; docs 20) */
	if (c->flags & RDMANY_CHAN_SHARED)
		return n;
	if (c->state == C_OPEN && !c->r_slot && c->l_slot && c->echoed && !chan_area_cleared(c)) {
		const uint8_t *s = c->peer->area + RDMANY_TABLE + (size_t)c->own_idx * RDMANY_SLOT_SIZE;
		uint32_t st = rdmany_load32(s + RDMANY_CH_STATE), gen = rdmany_load32(s + RDMANY_CH_GEN);
		if ((st == RDMANY_CH_OPEN || st == RDMANY_CH_CLOSED) && gen == c->echoed &&
		    rdmany_load32(s + RDMANY_CH_SRC_QPN) == c->dst_qpn && rdmany_load32(s + RDMANY_CH_DST_QPN) == c->src_qpn &&
		    rdmany_load32(s + RDMANY_CH_ECHO_GEN) == c->l_gen && rdmany_load32(s + RDMANY_CH_GEN) == gen) {
			c->r_slot = s;
			c->r_gen = gen;
		}
	}
	if ((c->state != C_UP && c->state != C_OPEN) || !c->r_slot || chan_area_cleared(c))
		return n;
	while (n < c->rq_adv) {
		uint64_t seq = n + 1;
		const uint8_t *slot = c->r_slot + RDMANY_CH_REC + RDMANY_REC_STRIDE * (seq % RDMANY_RING_LEN);
		uint64_t v = rdmany_load64(slot);
		if (!(v & RDMANY_REC_VALID) || RDMANY_REC_SEQ(v) != (seq & RDMANY_REC_SEQ_MASK) || rdmany_load64(slot) != v)
			break;
		n = seq;
	}
	return n;
}

/* The channel dies. The messages that had arrived whole are still taken, in order (chan_next_dead), as completions
 * InfiniBand made at their arrival; what comes after them is not, and the places of the other receives close at once,
 * not when they are flushed (those of the messages to be taken close as they are taken). */
static void chan_dead(struct rdmany_chan *c, const char *why)
{
	if (c->state != C_DEAD) {
		DBG("port %u: channel qp %u -> port %u qp %u is dead: %s", c->node->port, c->src_qpn,
		    c->peer->port, c->dst_qpn, why);
		c->drain_to = chan_arrived(c);
		for (uint64_t i = c->rq_done; i < c->rq_adv; i++)
			if (i >= c->drain_to)   /* those to be taken keep their places until they are */
				place_close(c, &c->rq[i % c->rq_cap]);
	}
	c->state = C_DEAD;
}

/* The channel dies at a record that breaks its rules (chan_consume): nothing of the ring is taken after it, that record
 * included, which the drain would otherwise offer again (chan_next_dead). */
static void chan_broke(struct rdmany_chan *c, const char *why)
{
	chan_dead(c, why);
	for (uint64_t i = c->rq_done; i < c->drain_to && i < c->rq_adv; i++)
		place_close(c, &c->rq[i % c->rq_cap]);
	c->drain_to = c->rq_done;
}

/* The channel's peer runs another release of the library (peer_header_ours said it, once for the peer): the channel
 * dies, and keeps the reason for its queue pair (rdmany_chan_refused). Node lock held. */
static void chan_refuse(struct rdmany_chan *c)
{
	snprintf(c->refused, sizeof(c->refused), "%s", c->peer->refused_why);
	chan_dead(c, "its peer runs another release of the library");
}

const char *rdmany_chan_refused(const struct rdmany_chan *c)
{
	return c->state == C_DEAD && c->refused[0] ? c->refused : NULL;
}

/* A channel that waits for its peer's slot (or, first, for its peer's header and page), its window up: if the link was
 * given up meanwhile (a cable's back end gives up at a frame lost or damaged toward a peer without stage R2,
 * backend_link.c), that slot never comes, and its receives would wait for ever. peer_up looks at the control page only while the window is not up, and chan_idle only
 * once the channel is up: so it is looked at here, as often as peer_up looks, once per period for all the channels
 * that wait toward that peer (a read of the control page each, per channel, made thousands of waiting channels cost
 * the helper's walk milliseconds: rv-unsettled-cost). A verdict of gone forgets the peer, whose other channels die at
 * their next look (their epoch). 1 when the channel died. Node lock held. */
static int chan_open_gone(struct rdmany_chan *c)
{
	struct rdmany_peer *p = c->peer;
	uint64_t now = now_ns();
	uint32_t state = 0;

	if (now < p->next_gone_ns)
		return 0;
	p->next_gone_ns = now + RDMANY_ATTACH_PERIOD_NS;
	if (ctl_rd(c->node, RDMANY_CTL_PEER(p->slot, RDMANY_PEER_STATE), &state) || state == 0xFFFFFFFFu ||
	    ((state & RDMANY_PS_PRESENT) && (state & RDMANY_PS_WINDOW)))
		return 0;
	chan_dead(c, "the manager reports the peer or the window gone while the channel waited for it");
	if (p->state == P_UP)
		peer_set_state(p, P_REGISTERED);
	peer_forget(p, "the manager reports the peer or the window gone");
	return 1;
}

/* The back end's peer session now (rdmany_rma_ops.session); 0: none, or a back end without sessions. */
static inline uint64_t link_session(const struct rdmany_node *n)
{
	const struct rdmany_rma_ops *ro = n->ops->rma;

	return ro && ro->session ? ro->session(n->ep) : 0;
}

/* Set-up steps of a channel. Node lock held. */
static void chan_slow(struct rdmany_chan *c, int force)
{
	struct rdmany_peer *p = c->peer;
	struct rdmany_link_ep *ep = c->node->ep;

	if (c->state == C_DEAD || c->state == C_UP)
		return;
	/*
	 * The back end's peer session, read before anything of the peer is looked at in this call (its header, by peer_up
	 * and peer_sync_session; its slot, below). It becomes the binding's session (rma_session) where the channel writes
	 * its slot and where it comes up. Read first, it is the session of the process whose header and slot this call
	 * finds, or of an earlier one, never of a later one:
	 *   - a hello of a later process taken before the read voided the header of the process the channel is bound to
	 *     before the back end's session changed (backend_link.c, tb_rx_hello: lb_void_header, then the session), so the
	 *     looks below find the void header or the later process's, and the channel dies (its epoch) before it keeps
	 *     the session; unless that header is the same process's (a process that took this end for lost takes a new
	 *     session of the link and keeps its own: tb_new_session);
	 *   - a hello taken after the read leaves the channel with the earlier session: nothing is placed or offered for
	 *     it any more (chan_session_now, rx_open), what was stored for it is dropped (tb_write), and the channel dies
	 *     at its next look (the void header, or its peer's slot cleared with this end's receive area: tb_clear_area).
	 * Read after the slot, the session could be that of the next process, whose hello came between the slot's load and
	 * the read: the channel, bound to the earlier process, then placed its receives for the next one until its next
	 * look.
	 */
	uint64_t session = link_session(c->node);
	if (c->mgr_epoch != c->node->mgr_epoch) {
		chan_dead(c, "the manager restarted");
		return;
	}
	/* A channel that has written its slot, or backed its page for the peer's (it waits for the peer's header), belongs
	 * to the peer's process it was bound to: once that one is given up (peer_forget, by another channel or a
	 * binding), it dies at once, window up or not. Before, the look waited for the window to come back, which a link
	 * given up never does: its receives waited for ever. */
	if ((c->state == C_PAGED || c->state == C_OPEN) && c->epoch != p->epoch) {
		chan_dead(c, "the peer restarted");
		return;
	}
	if (peer_up(p, force))
		return;
	if (c->mgr_epoch != c->node->mgr_epoch) {
		chan_dead(c, "the manager restarted");
		return;
	}
	peer_sync_session(p);
	if (c->epoch != p->epoch) {
		chan_dead(c, "the peer restarted");
		return;
	}
	if (peer_refused(p)) {
		chan_refuse(c);         /* before anything of this channel is written into that peer's memory */
		return;
	}
	if ((c->state == C_PAGED || c->state == C_OPEN) && !force && chan_open_gone(c))
		return;
	if (c->state == C_INIT) {
		/* this end's side: the pair's allocators, then the page of the table that the peer writes this queue
		 * pair's slot into, in this end's memory, backed and its bit published */
		if (pair_make(p)) {
			chan_dead(c, "no memory for the pair's allocators");
			return;
		}
		page_back(p, c->own_idx);
		c->state = C_PAGED;
	}
	if (c->state == C_PAGED) {
		/* the peer's side: its header says where its table is (its k) and its bitmap whether the page that
		 * holds the peer queue pair's slot is backed; only then is this end's slot written there */
		if (!p->remote_session || peer_map_layout(p))
			return;
		unsigned top = (1u << p->peer_k) - 1, idx = c->dst_qpn & top;
		if (!c->dst_idx) {
			if (idx < RDMANY_QPN_IDX_FIRST || idx == top) {
				snprintf(c->refused, sizeof(c->refused), "its peer queue pair's number %u has index %u, "
					 "which its peer does not hand out (its numbers have %u-bit indices, 2 to %u)",
					 c->dst_qpn, idx, p->peer_k, top - 1);
				fprintf(stderr, "rdmany: port %u: queue pair %u: %s; the queue pair fails\n", c->node->port,
					c->src_qpn, c->refused);
				chan_dead(c, "a peer queue pair number of no index");
				return;
			}
			for (struct rdmany_chan *o = p->chans; o; o = o->next_on_peer)
				if (o != c && o->dst_idx == idx && o->state != C_DEAD && o->epoch == c->epoch) {
					snprintf(c->refused, sizeof(c->refused), "queue pair %u of this end is bound toward "
						 "index %u of its peer already (queue pair %u there; this one names %u): one slot "
						 "cannot serve two", o->src_qpn, idx, o->dst_qpn, c->dst_qpn);
					fprintf(stderr, "rdmany: port %u: queue pair %u: %s; the queue pair fails\n",
						c->node->port, c->src_qpn, c->refused);
					chan_dead(c, "another queue pair of this end is bound toward that index");
					return;
				}
			c->dst_idx = idx;
		}
		unsigned page = idx >> (RDMANY_PAGE_LOG2 - RDMANY_SLOT_LOG2);
		if (!c->node->no_page_wait &&
		    !(rdmany_load64(p->hdr + RDMANY_HDR_BITMAP + 8 * (page / 64)) >> (page % 64) & 1))
			return;
		uint8_t *s = p->win_tab + (size_t)idx * RDMANY_SLOT_SIZE;
		rdmany_uc_store32(ep, s + RDMANY_CH_STATE, 0);
		for (unsigned i = 0; i < RDMANY_RING_LEN; i++) {
			rdmany_uc_store64(ep, s + RDMANY_CH_REC + RDMANY_REC_STRIDE * i, 0);
			rdmany_uc_store64(ep, s + RDMANY_CH_REC + RDMANY_REC_STRIDE * i + RDMANY_REC_TAIL, 0);
			rdmany_uc_store64(ep, s + RDMANY_CH_CRED + 8 * i, 0);
		}
		rdmany_uc_store32(ep, s + RDMANY_CH_FLAGS, (c->flags & RDMANY_CHAN_ACKED) ? RDMANY_CHF_ACK : 0);
		rdmany_uc_store64(ep, s + RDMANY_CH_TAKEN, 0);
		rdmany_uc_store32(ep, s + RDMANY_CH_ECHO_GEN, 0);
		if (!++c->node->chan_gen)
			++c->node->chan_gen;
		c->l_gen = c->node->chan_gen;
		c->echoed = 0;
		/* the count of clears from here (chan_arrived, for a channel that dies before it is up; set again at C_UP) */
		c->clears = c->node->rx_clears ? __atomic_load_n(c->node->rx_clears, __ATOMIC_ACQUIRE) : 0;
		rdmany_uc_store32(ep, s + RDMANY_CH_GEN, c->l_gen);
		rdmany_uc_store32(ep, s + RDMANY_CH_SRC_QPN, c->src_qpn);
		rdmany_uc_store32(ep, s + RDMANY_CH_DST_QPN, c->dst_qpn);
		rdmany_uc_store32(ep, s + RDMANY_CH_STATE, RDMANY_CH_OPEN);
		c->l_slot = s;
		c->rma_session = session;       /* its receives are placed from here on, for this session only */
		c->state = C_OPEN;
	}
	if (c->state == C_OPEN) {
		const uint8_t *in = p->hdr;
		if (rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE ||
		    rdmany_load32(in + RDMANY_HDR_STATE) != RDMANY_STATE_READY)
			return;
		peer_sync_session(p);
		if (c->epoch != p->epoch) {
			chan_dead(c, "the peer restarted");
			return;
		}
		if (!p->remote_session) {
			if (peer_refused(p))
				chan_refuse(c);
			return;
		}
		/* The peer's slot for this channel: at this end's own index, in this end's memory, with the reverse
		 * numbers. It is taken only once it echoes this end's slot (RDMANY_CH_ECHO_GEN: the generation of the slot
		 * its writer took for its binding), and this end's echoes it. With the same numbers on both sides (a queue
		 * pair reset and bound again keeps its number, and so may its peer's) the slot of the peer's earlier
		 * binding reads as the new one's until the peer's close of it arrives; a slot left open by a process that
		 * ended without closing reads so for ever. Neither echoes this end's new slot, whose generation is new (and,
		 * from another process, from another random start): a channel brought up on such a slot died with the
		 * late close, took the earlier life's records still in its ring for new ones (os-reset-held, seen on a
		 * Mac; qp-reset-rebind and its kin), or took a dead process's message as its successor's
		 * (rv-peer-restart-stale). A peer that keeps a queue pair whose channel is not up yet takes this end's new
		 * slot and echoes it, as it takes a first one. Each end stores its echo once per peer slot it takes (one
		 * store at binding); the pair is up one one-way trip later than before, and the end that bound last, which
		 * found the peer's slot there already, a round trip later. Nothing changes once the channel is up. */
		const uint8_t *s = p->area + RDMANY_TABLE + (size_t)c->own_idx * RDMANY_SLOT_SIZE;
		uint32_t st = rdmany_load32(s + RDMANY_CH_STATE), gen = rdmany_load32(s + RDMANY_CH_GEN);
		int nums = rdmany_load32(s + RDMANY_CH_SRC_QPN) == c->dst_qpn && rdmany_load32(s + RDMANY_CH_DST_QPN) == c->src_qpn;
		uint32_t echo = rdmany_load32(s + RDMANY_CH_ECHO_GEN), flags = rdmany_load32(s + RDMANY_CH_FLAGS);
		/* the state and the generation again, after the fields: a slot that its writer set up again between the
		 * loads (the state cleared first, the generation and the numbers written, the state last) is not read as
		 * one; the next look reads it whole */
		if (rdmany_load32(s + RDMANY_CH_STATE) != st || rdmany_load32(s + RDMANY_CH_GEN) != gen)
			return;
		if (st != RDMANY_CH_OPEN || !nums) {
			c->waiting = st == RDMANY_CH_CLOSED && nums ? W_CLOSED : W_NONE;
			return;
		}
		if (gen != c->echoed) {
			rdmany_uc_store32(ep, c->l_slot + RDMANY_CH_ECHO_GEN, gen);
			c->echoed = gen;
		}
		if (echo != c->l_gen) {
			c->waiting = echo ? W_OLD_ECHO : W_NO_ECHO;
			return;
		}
		c->waiting = W_NONE;
		c->r_slot = s;
		c->r_gen = gen;
		c->peer_acks = (flags & RDMANY_CHF_ACK) != 0;
		/* The binding's session: the back end's peer session read at the start of this call, before the slot just
		 * loaded (see there): the session that wrote that slot, after its hello was taken, or an earlier one if
		 * a hello came between the read and the load, in which case this end's receive area was cleared and the
		 * peer's header voided, so that this channel dies at its next look (chan_idle) having placed nothing,
		 * offered nothing and taken no record as a write with immediate for the next process: those match only
		 * entries of this session. A back end without the operation reads 0, which no entry is applied under
		 * (backend.h) */
		c->rma_session = session;
		c->clears = c->node->rx_clears ? __atomic_load_n(c->node->rx_clears, __ATOMIC_ACQUIRE) : 0;
		c->state = C_UP;
		c->next_slow_ns = 0;      /* chan_idle's own period starts from its first look */
		DBG("port %u: channel qp %u <-> port %u qp %u established (indices %u/%u)", c->node->port, c->src_qpn,
		    p->port, c->dst_qpn, c->own_idx, c->dst_idx);
	}
}

static void chan_slow_locked(struct rdmany_chan *c, int force)
{
	pthread_mutex_lock(&c->node->lock);
	chan_slow(c, force);
	pthread_mutex_unlock(&c->node->lock);
}

static int slow_check_busy(void)
{
	static _Atomic int cached = -1;         /* as debug_on */
	int v = atomic_load_explicit(&cached, memory_order_relaxed);
	if (v < 0) {
		v = env_long("RDMANY_SLOW_CHECK_BUSY", 0) != 0;
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v;
}

/* Nothing to do on an established channel: is the peer still there? */
/* The peer's process left in order: its header in my memory says closed (rdmany_node_close writes it before
 * anything else goes). A killed process leaves a header that says ready; a void one is its link's verdict. */
static int peer_left_in_order(const struct rdmany_peer *p)
{
	return rdmany_load32(p->hdr + RDMANY_HDR_MAGIC) == RDMANY_HDR_MAGIC_VALUE &&
	       rdmany_load32(p->hdr + RDMANY_HDR_STATE) == RDMANY_STATE_CLOSED;
}

int rdmany_chan_peer_closed(const struct rdmany_chan *c)
{
	return c->state == C_DEAD && c->peer_closed;
}

int rdmany_chan_peer_hdr_closed(const struct rdmany_chan *c)
{
	return c->peer && c->peer->hdr && peer_left_in_order(c->peer);
}

const char *rdmany_chan_waiting(const struct rdmany_chan *c)
{
	if (c->state != C_OPEN)
		return NULL;
	switch (c->waiting) {
	case W_NO_ECHO:
		return "its peer's queue pair has not taken this binding (it has not looked since this end's slot came)";
	case W_OLD_ECHO:
		return "its peer's queue pair answers an earlier binding of this queue pair's number and has not taken this "
		       "one (it was not bound again since this end's was reset, or has not looked since); a queue pair reset "
		       "and bound again needs its peer's reset and bound again too";
	case W_CLOSED:
		return "its peer's queue pair of that number closed its binding and has not bound again";
	default:
		return NULL;
	}
}

unsigned long rdmany_chan_recv_posted(const struct rdmany_chan *c)
{
	return (unsigned long)(c->rq_posted - c->rq_done);
}

static void chan_idle(struct rdmany_chan *c);

/* Has the peer closed this channel, left, or been replaced since this end last looked? The looks of chan_idle that
 * cost a load each: the peer's epoch, its slot's state and generation, its header's magic and state. An established
 * channel only. */
static inline int chan_peer_moved(const struct rdmany_chan *c)
{
	const struct rdmany_peer *p = c->peer;

	return c->epoch != __atomic_load_n(&p->epoch, __ATOMIC_RELAXED) ||
	       rdmany_load32(c->r_slot + RDMANY_CH_STATE) != RDMANY_CH_OPEN || rdmany_load32(c->r_slot + RDMANY_CH_GEN) != c->r_gen ||
	       rdmany_load32(p->hdr + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE ||
	       rdmany_load32(p->hdr + RDMANY_HDR_STATE) != RDMANY_STATE_READY;
}

/*
 * A send is about to take a credit on an established channel: a close of the peer that has reached this host is
 * taken now, as an empty poll would take it (chan_idle), rather than at the next empty poll. Otherwise the send uses
 * a credit the peer left (a receive of its, still posted when it closed, or an eager credit), goes into a window
 * nobody reads and completes with success (a rank that slept between two collectives while its peer left). 1 when
 * the channel is dead: it is, as when a send finds no credit and the close is seen there.
 */
static int chan_closed_at_post(struct rdmany_chan *c)
{
	if (__builtin_expect(!chan_peer_moved(c), 1))
		return 0;
	chan_idle(c);
	return c->state == C_DEAD;
}

static void chan_idle(struct rdmany_chan *c)
{
	struct rdmany_peer *p = c->peer;
	const uint8_t *in = p->hdr;
	uint64_t known;

#ifdef RDMANY_TESTING
	if (c->node->test_look_nap_ms > 0 && chan_peer_moved(c)) {
		struct timespec nap = { c->node->test_look_nap_ms / 1000, c->node->test_look_nap_ms % 1000 * 1000000L };
		c->node->test_look_nap_ms = 0;  /* once */
		nanosleep(&nap, NULL);
	}
#endif
	if (c->epoch != __atomic_load_n(&p->epoch, __ATOMIC_RELAXED)) {
		/* The peer was seen gone or restarted elsewhere (by another channel, or by a binding). Looked at
		 * first: once a new header has been learnt the session matches again, and the slot read below may
		 * already be the new process's. */
		c->peer_closed = peer_left_in_order(p);
		chan_dead(c, "the peer restarted");
		return;
	}
	/* The session the looks below are about: read once, without the lock (see struct rdmany_peer). */
	known = __atomic_load_n(&p->remote_session, __ATOMIC_RELAXED);
	if (rdmany_load32(c->r_slot + RDMANY_CH_STATE) != RDMANY_CH_OPEN || rdmany_load32(c->r_slot + RDMANY_CH_GEN) != c->r_gen) {
		/* In order when its process left in order, or lives on with the session this channel knows. The
		 * header's state is read ONCE. A peer that closes stores the slot's state and then the header's,
		 * and on a cable this end's helper thread may be applying those two stores while this thread
		 * looks (lb_progress does not wait for it): with the state read once per case, a header that
		 * went from ready to closed between the two reads was neither, and a peer that left in order
		 * was taken for a lost one (its receives flushed under the quiet rule).
		 * A session of 0 is none: another thread gave the peer up (peer_forget, which voids the header's
		 * session and leaves its magic and state) between this channel's epoch look and the session's. A
		 * header that reads ready with a session of 0 is then that verdict, not a peer that lives on, and
		 * only a closed header says the peer left in order (as peer_left_in_order, once the epoch tells). */
		uint32_t hstate = rdmany_load32(in + RDMANY_HDR_STATE);

		c->peer_closed = rdmany_load32(in + RDMANY_HDR_MAGIC) == RDMANY_HDR_MAGIC_VALUE &&
				 (hstate == RDMANY_STATE_CLOSED ||
				  (hstate == RDMANY_STATE_READY && known && rdmany_load64(in + RDMANY_HDR_SESSION) == known));
		if (!c->peer_closed)
			DBG("port %u: peer %u closed the queue pair and did not leave in order: header magic %08x session "
			    "%016llx (known %016llx) state %u", c->node->port, p->port, rdmany_load32(in + RDMANY_HDR_MAGIC),
			    (unsigned long long)rdmany_load64(in + RDMANY_HDR_SESSION), (unsigned long long)known, hstate);
		chan_dead(c, "the peer closed the queue pair");
		return;
	}
	if (rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE ||
	    rdmany_load64(in + RDMANY_HDR_SESSION) != known ||
	    rdmany_load32(in + RDMANY_HDR_STATE) != RDMANY_STATE_READY) {
		DBG("port %u: header of peer %u: magic %08x session %016llx (known %016llx) state %u", c->node->port, p->port,
		    rdmany_load32(in + RDMANY_HDR_MAGIC), (unsigned long long)rdmany_load64(in + RDMANY_HDR_SESSION),
		    (unsigned long long)known, rdmany_load32(in + RDMANY_HDR_STATE));
		chan_dead(c, "the peer closed or restarted");
		/* A void or closed header: the session is given up now, so that a queue pair opened before the new
		 * process's header arrives lives (looked at again under the lock: a new header may have been learnt
		 * since; a peer rewriting its header with the same session is no loss) */
		c->peer_closed = peer_left_in_order(p);
		pthread_mutex_lock(&c->node->lock);
		if (peer_header_gone(p))
			peer_forget(p, "its header is void or closed");
		pthread_mutex_unlock(&c->node->lock);
		return;
	}
	if ((++c->idle & 0x3FF) != 0)
		return;
	uint64_t now = now_ns();
	if (now < c->next_slow_ns)
		return;
	/* A control page access costs tens of microseconds (the manager answers
	 * it): seldom, and never while messages flow. */
	long period_ms = c->node->slow_check_ms;
	if (!period_ms)
		return;
	if (!c->next_slow_ns) {
		c->next_slow_ns = now + (uint64_t)period_ms * 1000000ull;
		return;
	}
	c->next_slow_ns = now + (uint64_t)period_ms * 1000000ull;
	/* The peer delivered messages during the period, or more sends completed
	 * than credits can have been outstanding when it began (so the peer
	 * issued one since): it is there, and so is its window toward this
	 * host. The look at the control page (two reads answered by the manager,
	 * about 170 us on the card, which every channel paid once a second in
	 * the middle of its traffic: the 100 us latency outliers of the perf
	 * note) waits for a period without that evidence.
	 * RDMANY_SLOW_CHECK_BUSY=1 keeps the unconditional look. */
	int alive = c->stats.rx_msgs != c->slow_rx_mark ||
		    c->stats.tx_msgs - c->slow_tx_mark > RDMANY_RING_LEN;
	c->slow_rx_mark = c->stats.rx_msgs;
	c->slow_tx_mark = c->stats.tx_msgs;
	if (alive && !slow_check_busy())
		return;
	uint32_t state = 0;
	pthread_mutex_lock(&c->node->lock);
	int restarted = node_check_manager(c->node);
	int rc = ctl_rd(c->node, RDMANY_CTL_PEER(p->slot, RDMANY_PEER_STATE), &state);
	known = p->remote_session;              /* the session the verdict below is about */
	pthread_mutex_unlock(&c->node->lock);
	if (restarted || c->mgr_epoch != __atomic_load_n(&c->node->mgr_epoch, __ATOMIC_RELAXED)) {
		chan_dead(c, "the manager restarted");
		return;
	}
	if (rc || state == 0xFFFFFFFFu)
		return;                 /* the control page did not answer: no verdict */
	if (!(state & RDMANY_PS_PRESENT) || !(state & RDMANY_PS_WINDOW)) {
		chan_dead(c, "the manager reports the peer or the window gone");
		/* The next binding to this peer checks the registration and waits
		 * for the window again before it writes anything through it. The
		 * session is given up now (peer_forget), unless a new one was learnt
		 * since the look: that one came after the verdict. */
		pthread_mutex_lock(&c->node->lock);
		if (p->state == P_UP)
			peer_set_state(p, P_REGISTERED);
		if (p->remote_session == known)
			peer_forget(p, "the manager reports the peer or the window gone");
		pthread_mutex_unlock(&c->node->lock);
	}
}

int rdmany_chan_open(struct rdmany_node *n, uint32_t peer_port, uint32_t src_qpn, uint32_t dst_qpn,
		  unsigned rq_depth, struct rdmany_chan **out)
{
	return rdmany_chan_open_flags(n, peer_port, src_qpn, dst_qpn, rq_depth, 0, out);
}

uint64_t rdmany_chan_sent(const struct rdmany_chan *c)
{
	return c->tx_seq;
}

int rdmany_chan_taken(struct rdmany_chan *c, uint64_t *taken)
{
	uint64_t a, b;

	if (c->state != C_UP && c->state != C_DEAD)
		return -EAGAIN;
	/* The caller waits for the peer's word on messages it sent: they must have left (a commit point),
	 * and what the peer wrote since must be applied. A queue that carries only send completions is
	 * polled without any receive being looked at, and nothing else on that path does either: without
	 * this the word was seen only when the link's helper thread next ran (a millisecond). */
	rdmany_progress(c->node->ep, 1);
	/* The peer's store may be under way: two equal looks, and never beyond what was sent. On a dead
	 * channel the count still stands if the slot is still that channel's (its last word before it went). */
	if (c->r_slot && rdmany_load32(c->r_slot + RDMANY_CH_GEN) == c->r_gen) {
		a = rdmany_load64(c->r_slot + RDMANY_CH_TAKEN);
		b = rdmany_load64(c->r_slot + RDMANY_CH_TAKEN);
		if (a == b && a > c->taken && a <= c->tx_seq && rdmany_load32(c->r_slot + RDMANY_CH_GEN) == c->r_gen)
			c->taken = a;
	}
	*taken = c->taken;
	return c->state == C_DEAD ? -EPIPE : 0;
}

#ifdef RDMANY_TESTING
/* Tests only, in the suite's own copy of the library (rdmany/engine/Makefile, RDMANY_TESTING; a library built to be used has
 * none of this): RDMANY_TEST_IMM_FORGE=<how>[:<n>], read at a channel's opening, makes this channel's next record of
 * that kind lie, once, as a peer that is not this library might write it:
 *   len:<n>    a write with immediate's record says length n, not the write's;
 *   write      a plain send's record says a write with immediate (RDMANY_REC_IMM, RDMANY_TAIL_WRITE), no write before it;
 *   flags:<f>  a message with an immediate carries tail flags f;
 *   norec      a write with immediate leaves without its record (its write applied, nothing to take it).
 * What the receiver must make of the first three: the channel ends. */
#define FORGE_LEN    1
#define FORGE_WRITE  2
#define FORGE_FLAGS  3
#define FORGE_NOREC  4

static void chan_forge_read(struct rdmany_chan *c)
{
	const char *v = getenv("RDMANY_TEST_IMM_FORGE");

	if (!v || !*v)
		return;
	if (!strncmp(v, "len:", 4)) {
		c->forge = FORGE_LEN;
		c->forge_val = (uint32_t)strtoul(v + 4, NULL, 0);
	} else if (!strcmp(v, "write")) {
		c->forge = FORGE_WRITE;
	} else if (!strncmp(v, "flags:", 6)) {
		c->forge = FORGE_FLAGS;
		c->forge_val = (uint32_t)strtoul(v + 6, NULL, 0);
	} else if (!strcmp(v, "norec")) {
		c->forge = FORGE_NOREC;
	}
}

/* The forgery of kind `how` is due on this channel: 1, once. */
static int chan_forge(struct rdmany_chan *c, int how)
{
	if (__builtin_expect(c->forge != how, 1))
		return 0;
	c->forge = 0;
	return 1;
}
#endif

int rdmany_chan_open_flags(struct rdmany_node *n, uint32_t peer_port, uint32_t src_qpn, uint32_t dst_qpn,
			unsigned rq_depth, unsigned flags, struct rdmany_chan **out)
{
	struct rdmany_peer *p = find_peer(n, peer_port);
	struct rdmany_chan *c;

	if (!p)
		return -EHOSTUNREACH;
	if (!(c = calloc(1, sizeof(*c))))
		return -ENOMEM;
	if (rq_depth < 1)
		rq_depth = 1;
	c->rq = calloc(rq_depth, sizeof(*c->rq));
	if (!c->rq) {
		free(c);
		return -ENOMEM;
	}
	c->rq_cap = rq_depth;
	c->node = n;
	c->peer = p;
	if (n->prof)
		c->prof = calloc(1, sizeof(*c->prof));
	/* a shared channel's credits already go ahead of any receive (rdmany_chan_offer): no eager credits of its own */
	c->eager_max = (flags & RDMANY_CHAN_SHARED) ? 0 : n->eager;
	c->src_qpn = src_qpn;
	c->dst_qpn = dst_qpn;
	c->flags = flags;
#ifdef RDMANY_TESTING
	chan_forge_read(c);
#endif
	c->own_idx = src_qpn & ((1u << n->qpn_bits) - 1);
	if ((dst_qpn & ((1u << RDMANY_QPN_BITS_MAX) - 1)) < RDMANY_QPN_IDX_FIRST) {
		/* index 0 or 1 whatever the peer's width: no queue pair's slot */
		fprintf(stderr, "rdmany: port %u: queue pair %u cannot be bound toward queue pair %u of port %u: that number "
			"has index %u at every width, which no queue pair is handed\n", n->port, src_qpn, dst_qpn, peer_port,
			dst_qpn & 1);
		free(c->prof);
		free(c->rq);
		free(c);
		return -EINVAL;
	}
	int busy = 0;
	pthread_mutex_lock(&n->lock);
	/* one channel of this end per peer queue pair: two would share the slot at its index */
	for (struct rdmany_chan *o = p->chans; o && !busy; o = o->next_on_peer)
		busy = o->dst_qpn == dst_qpn && o->state != C_DEAD && o->epoch == p->epoch;
	if (!busy && c->own_idx >= RDMANY_QPN_IDX_FIRST && c->own_idx != (1u << n->qpn_bits) - 1) {
		c->next_on_peer = p->chans;
		p->chans = c;
	}
	peer_sync_session(p);
	c->epoch = p->epoch;
	node_check_manager(n);
	c->mgr_epoch = n->mgr_epoch;
	pthread_mutex_unlock(&n->lock);
	if (busy || p->chans != c) {
		if (busy)
			fprintf(stderr, "rdmany: port %u: queue pair %u: another queue pair of this end is bound toward "
				"queue pair %u of port %u already: one slot cannot serve two\n", n->port, src_qpn, dst_qpn,
				peer_port);
		else
			fprintf(stderr, "rdmany: port %u: queue pair %u has no index in this end's table of 2^%u slots\n",
				n->port, src_qpn, n->qpn_bits);
		free(c->prof);
		free(c->rq);
		free(c);
		return busy ? -EBUSY : -EINVAL;
	}
	uint64_t deadline = now_ns() + (uint64_t)n->connect_timeout_ms * 1000000ull, paged = 0;
	for (;;) {
		chan_slow_locked(c, 1);
		if (c->state != C_INIT && c->state != C_PAGED)
			break;
		if (!n->connect_timeout_ms || now_ns() >= deadline)
			break;
		if (c->state == C_PAGED) {
			/* This end's slot waits for the peer's header (where its table is) and its bit for the page.
			 * A peer that binds at about the same time gets this end's slot, and the credits of receives
			 * posted before, written here at the binding; past a second
			 * the binding returns, and the next call on the channel (or a glue's settle) writes them.
			 * Memory looks only: what arrived is applied and what this end stored leaves first.
			 * A peer at this end's own port is this end (a device's loop node, docs section 29): its queue
			 * pair binds after this call returns, on this thread or another of the process, so nothing is
			 * waited for. */
			if (p->port == n->port)
				break;
			if (!paged)
				paged = now_ns() + 1000000000ull;
			if (now_ns() >= paged)
				break;
			rdmany_progress(n->ep, 1);
			struct timespec nap = { 0, 1000000 };
			nanosleep(&nap, NULL);
			continue;
		}
		/* each look is a control page read answered by the manager: seldom */
		struct timespec nap = { 0, 20000000 };
		nanosleep(&nap, NULL);
	}
	if (c->state == C_INIT && n->connect_timeout_ms) {
		fprintf(stderr, "rdmany: port %u: no window toward port %u after %u ms "
			"(the peer has not registered, or the manager refuses the links)\n",
			n->port, peer_port, n->connect_timeout_ms);
		rdmany_chan_close(c);
		return -ETIMEDOUT;
	}
	*out = c;
	return 0;
}

/* A receive is done (its message arrived, it was flushed, or its channel closes): what was taken for its credits goes
 * back, and the place of its direct placement closes. */
static void bounce_release(struct rdmany_chan *c, struct rdmany_rq_entry *e)
{
	place_close(c, e);
	if (e->dref) {
		spin_lock(&c->peer->lock);
		region_unref(c->peer, e->off);
		spin_unlock(&c->peer->lock);
		e->dref = 0;
	}
	if ((e->direct || !e->alen) && !e->ealen)
		return;
	spin_lock(&c->peer->lock);
	if (!e->direct && e->alen)
		alloc_put(&c->peer->bounce, e->off, e->alen);
	if (e->ealen) {
		alloc_put(&c->peer->bounce, e->eoff, e->ealen);
		c->peer->eager_held -= e->ealen;
	}
	spin_unlock(&c->peer->lock);
	e->alen = 0;
	e->ealen = 0;
}

/* One line per size class that carried messages, on stderr. */
static void prof_report(struct rdmany_chan *c)
{
	struct rdmany_prof *f = c->prof;
	double t = prof_ns_per_tick();

	if (!f)
		return;
	fprintf(stderr, "rdmany-prof chan port=%u peer=%u qp=%u: polls empty=%llu hit=%llu; credits n=%llu store_ns=%.0f; "
		"no-credit tries=%llu; eager issued=%llu used=%llu replaced=%llu\n", c->node->port, c->peer->port, c->src_qpn,
		(unsigned long long)f->poll_empty, (unsigned long long)f->poll_hit, (unsigned long long)f->cred_n,
		f->cred_n ? (double)f->cred_store * t / (double)f->cred_n : 0.0, (unsigned long long)c->stats.tx_nocredit,
		(unsigned long long)f->eager_n, (unsigned long long)f->eager_used, (unsigned long long)f->eager_replaced);
	for (unsigned k = 0; k < RDMANY_PROF_CLASSES; k++) {
		struct rdmany_prof_row *r = &f->row[k];
		if (!r->tx_n && !r->rx_n)
			continue;
		fprintf(stderr, "rdmany-prof   size<=%zu: tx n=%llu copy_ns=%.0f fence_ns=%.0f record_ns=%.0f "
			"waited n=%llu wait_ns=%.0f | rx n=%llu copyout_ns=%.0f\n", (size_t)1 << k,
			(unsigned long long)r->tx_n, r->tx_n ? (double)r->tx_copy * t / (double)r->tx_n : 0.0,
			r->tx_n ? (double)r->tx_fence * t / (double)r->tx_n : 0.0,
			r->tx_n ? (double)r->tx_rec * t / (double)r->tx_n : 0.0, (unsigned long long)r->tx_wait_n,
			r->tx_wait_n ? (double)r->tx_wait * t / (double)r->tx_wait_n : 0.0, (unsigned long long)r->rx_n,
			r->rx_n ? (double)r->rx_copy * t / (double)r->rx_n : 0.0);
	}
}

void rdmany_chan_close(struct rdmany_chan *c)
{
	struct rdmany_node *n;
	if (!c)
		return;
	n = c->node;
	/* no request of the peer lands for this queue pair from here on */
	if (n->ops->rma)
		n->ops->rma->qp_del(n->ep, c->src_qpn);
	pthread_mutex_lock(&n->lock);
	if (c->l_slot && c->peer->state == P_UP && c->epoch == c->peer->epoch)
		rdmany_uc_store32(n->ep, c->l_slot + RDMANY_CH_STATE, RDMANY_CH_CLOSED);
	for (uint64_t i = c->rq_done; i < c->rq_adv; i++)
		bounce_release(c, &c->rq[i % c->rq_cap]);
	for (struct rdmany_chan **pc = &c->peer->chans; *pc; pc = &(*pc)->next_on_peer)
		if (*pc == c) {
			*pc = c->next_on_peer;
			break;
		}
	pthread_mutex_unlock(&n->lock);
	/* off its peer before anything is freed: the walk at exit reports the channels it finds there, under the
	 * node's lock (nodes_detach_at_exit) */
	prof_report(c);
	free(c->prof);
	free(c->rq);
	free(c);
}

int rdmany_chan_ready(struct rdmany_chan *c)
{
	rdmany_progress(c->node->ep, 1);
	if (c->state == C_UP)
		return 1;
	if (c->state != C_DEAD)
		chan_slow_locked(c, 0);
	return c->state == C_UP ? 1 : c->state == C_DEAD ? -EPIPE : 0;
}

static void advertise(struct rdmany_chan *c);

int rdmany_chan_settle(struct rdmany_chan *c)
{
	rdmany_progress(c->node->ep, 1);
	return rdmany_chan_settle_quiet(c);
}

int rdmany_chan_settle_quiet(struct rdmany_chan *c)
{
	if (c->state == C_DEAD)
		return -EPIPE;
	if (c->state != C_UP)
		chan_slow_locked(c, 0);
	if (c->state == C_DEAD)
		return -EPIPE;
	/* the peer may send as soon as it has a credit: receives posted before the channel existed get
	 * theirs here, as the first poll of the application would give them */
	if (c->state >= C_OPEN && (c->rq_adv < c->rq_posted || c->upgrades))
		advertise(c);
	return c->state == C_UP;
}

RDMANY_SAN_NOINLINE struct rdmany_link_ep *rdmany_chan_ep(const struct rdmany_chan *c)   /* a witness names it (backend.h) */
{
	return c->node->ep;
}

void rdmany_chan_get_stats(const struct rdmany_chan *c, struct rdmany_stats *stats)
{
	*stats = c->stats;
}

/*
 * May the channel place a receive and offer its credit now: is its binding's session the back end's peer session now?
 * 1 yes, or a back end without sessions. 0: its peer's process is gone or another took its place, and the channel has
 * not looked since (its next poll or send does: chan_idle, chan_closed_at_post). Without this a receive posted in that
 * moment, or one whose credit a poll issued before its look, was placed in caller memory and offered to whichever
 * process was the peer now: the next one could write that receive's buffer until the look closed the place (the
 * receive then completed flushed). Such a receive now waits, unplaced and with no credit out, and the look flushes it
 * as before. Read without the back end's lock: a hello taken after it is caught by rx_open, which checks the session
 * again under that lock, and by tb_write, which drops a credit stored for another session (rdmany_tx_session); the
 * channel then dies at its next look. One call into the back end per placement.
 */
static inline int chan_session_now(const struct rdmany_chan *c)
{
	const struct rdmany_rma_ops *ro = c->node->ops->rma;

#ifdef RDMANY_TESTING
	if (c->node->test_place_any)
		return 1;
#endif
	if (!ro || !ro->session)
		return 1;
	return c->rma_session && c->rma_session == ro->session(c->node->ep);
}

/* The session a channel's credits and places are for: its binding's (in a testing build with
 * RDMANY_TEST_PLACE_ANY_SESSION=1, places for the back end's session now, and credits untagged). */
#ifdef RDMANY_TESTING
#define CHAN_PLACE_SESSION(c)   ((c)->node->test_place_any ? link_session((c)->node) : (c)->rma_session)
#define CHAN_CRED_SESSION(c)    ((c)->node->test_place_any ? 0 : (c)->rma_session)
#else
#define CHAN_PLACE_SESSION(c)   ((c)->rma_session)
#define CHAN_CRED_SESSION(c)    ((c)->rma_session)
#endif

/* Choose where the message of one posted receive lands. 1 placed, 0 not now (the arena is full), -1 not for this
 * binding: its session is not the back end's peer session now (rx_open said so), nothing is placed. */
static int place(struct rdmany_chan *c, struct rdmany_rq_entry *e)
{
	struct rdmany_peer *p = c->peer;
	struct rdmany_node *n = c->node;
	size_t want = 0;
	int placed = 0;

	for (int i = 0; i < e->niov; i++)
		want += e->iov[i].len;
	if (e->shared)
		want = e->want;         /* no receive yet: the capacity the caller asked of the credit, in the arena */
	spin_lock(&p->lock);
	if (n->direct && e->niov == 1 && e->region && want && !((uintptr_t)e->iov[0].base & (RDMANY_CRED_UNIT - 1))) {
		int64_t base = region_offset(p, e->region, e->region_len);
		uint64_t off = (uint64_t)base + (uint64_t)((uint8_t *)e->iov[0].base - (uint8_t *)e->region), h = 0;
		uint32_t cap = want > RDMANY_CRED_CAP_MAX ? RDMANY_CRED_CAP_MAX : (uint32_t)want;
		/* a backend that applies its peer's writes itself lets the peer write only the places it was offered
		 * (rx_open), each until its receive is done (bounce_release, chan_dead): opened before the credit leaves,
		 * and only toward the binding's session (see chan_session_now) */
		place_close(c, e);              /* (none is open here: an entry is placed once) */
		int orc = base < 0 ? -ENOENT : !n->ops->rx_open ? 0 :
			  n->ops->rx_open(n->ep, p->area_bus + off, cap, CHAN_PLACE_SESSION(c), &h);
		if (orc == -ESTALE) {
			spin_unlock(&p->lock);
			return -1;
		}
		if (orc == 0) {
			struct rdmany_region *r = region_of_off(p, off);
			e->xh = h;
			e->direct = 1;
			e->off = off;
			e->cap = cap;
			if (r) {                /* the region's window range is this receive's until it completes */
				r->refs++;
				e->dref = 1;
			}
			e->alen = 0;
			placed = 1;
		}
	}
	if (!placed) {
		size_t arena = p->area_len - n->payload;
		size_t cap = want > arena ? arena : want;
		if (cap > RDMANY_CRED_CAP_MAX)
			cap = RDMANY_CRED_CAP_MAX & ~(size_t)(RDMANY_CRED_UNIT - 1);
		size_t alen = (cap + RDMANY_CRED_UNIT - 1) & ~(size_t)(RDMANY_CRED_UNIT - 1);
		if (!alen)
			alen = RDMANY_CRED_UNIT;
		int64_t off = alloc_get(&p->bounce, alen);
		if (off >= 0 && (uint64_t)off + alen - n->payload > p->st_bounce_hwm)
			p->st_bounce_hwm = (uint64_t)off + alen - n->payload;
		if (off >= 0) {
			e->direct = 0;
			e->off = (uint64_t)off;
			e->cap = (uint32_t)cap;
			e->alen = (uint32_t)alen;
			placed = 1;
		}
	}
	spin_unlock(&p->lock);
	e->placed = (uint8_t)placed;
	return placed;
}

static void cred_store(struct rdmany_chan *c, uint64_t seq, uint64_t value)
{
	uint64_t pt = c->prof ? prof_ticks() : 0;
	uint64_t was = rdmany_tx_session;

	/* tagged with the binding's session, as a send's stores are: if the peer's process changed after
	 * chan_session_now, the back end drops it (tb_write), and no credit of this binding reaches the next process */
	rdmany_tx_session = CHAN_CRED_SESSION(c);
	rdmany_uc_store64(c->node->ep, c->l_slot + RDMANY_CH_CRED + 8 * (seq % RDMANY_RING_LEN), value);
	rdmany_tx_session = was;
	if (c->prof) {
		c->prof->cred_store += prof_ticks() - pt;
		c->prof->cred_n++;
	}
	c->stats.credits++;
}

/* Capacity of a posted receive as the application gave it. */
static uint32_t rx_capacity(const struct rdmany_iov *iov, int niov)
{
	size_t want = 0;
	for (int i = 0; i < niov; i++)
		want += iov[i].len;
	return want > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)want;
}

/* The same as an eager credit can carry it: what the bounce arena holds. */
static uint32_t eager_capacity(const struct rdmany_chan *c, uint32_t want)
{
	size_t arena = c->peer->area_len - c->node->payload;
	if (want > arena)
		want = (uint32_t)arena;
	if (want > RDMANY_CRED_CAP_MAX)
		want = RDMANY_CRED_CAP_MAX & ~(uint32_t)(RDMANY_CRED_UNIT - 1);
	return want;
}

/* The posted form of a credit that went out eager: a receive that differs
 * from it. A larger one needs an extent of its own (the eager extent stays
 * until the record says which one the sender used). 1 done, 0 not now. */
static int upgrade(struct rdmany_chan *c, struct rdmany_rq_entry *e, uint64_t seq)
{
	if (e->want > e->ecap) {
		if (place(c, e) <= 0)
			return 0;               /* the arena is full, or not this binding's session: retried at the next poll */
		if (!e->direct && e->cap <= e->ecap) {
			/* nothing larger can be placed (the arena's limit): keep the eager extent */
			spin_lock(&c->peer->lock);
			alloc_put(&c->peer->bounce, e->off, e->alen);
			spin_unlock(&c->peer->lock);
			e->off = e->eoff;
			e->cap = e->ecap;
			e->alen = 0;
		}
	} else {
		e->off = e->eoff;
		e->cap = e->want;
		e->alen = 0;
		e->direct = 0;
		e->placed = 1;
	}
	cred_store(c, seq, RDMANY_CRED(seq, e->off, e->cap));
	if (c->prof)
		c->prof->eager_replaced++;
	e->upgrade = 0;
	return 1;
}

/* Publish credits for posted receives, in order, as far as placement allows;
 * then, with RDMANY_EAGER, credits ahead of the application. */
static void advertise(struct rdmany_chan *c)
{
	if (c->state < C_OPEN || c->state == C_DEAD)
		return;
	if (!chan_session_now(c))
		return;                 /* its peer's process changed: nothing is placed or offered (see there) */
	if (__builtin_expect(c->upgrades != 0, 0)) {
		uint64_t end = c->rq_adv < c->rq_posted ? c->rq_adv : c->rq_posted;
		for (uint64_t i = c->rq_done; i < end && c->upgrades; i++) {
			struct rdmany_rq_entry *e = &c->rq[i % c->rq_cap];
			if (e->upgrade && upgrade(c, e, i + 1))
				c->upgrades--;
		}
	}
	while (c->rq_adv < c->rq_posted && c->rq_adv - c->rq_done < RDMANY_RING_LEN) {
		struct rdmany_rq_entry *e = &c->rq[c->rq_adv % c->rq_cap];
		int placed = e->placed ? 1 : place(c, e);
		if (placed < 0)
			break;          /* not for this binding's session any more (rx_open): its next look ends it */
		if (!placed) {
			c->stats.credit_stalls++;
			/* The arena is full: retried at the next poll. That is an everyday moment under load.
			 * It is something else when this queue pair has no credit out at all and stays so:
			 * the peer cannot send to it, and waits without a word. Say it once. */
			if (c->rq_adv == c->rq_done && !c->stall_said) {
				uint64_t now = now_ns();
				if (!c->stall_since_ns) {
					c->stall_since_ns = now;
				} else if (now - c->stall_since_ns > 1000000000ull) {
					c->stall_said = 1;
					fprintf(stderr, "rdmany: port %u: queue pair %u has receives posted and none "
						"can be offered to its peer (port %u, queue pair %u): the bounce arena this "
						"host receives into from that peer (%llu MiB, RDMANY_BOUNCE_LOG2) is taken "
						"by receives posted on other queue pairs. The peer's sends to this one wait "
						"until some of those complete.\n",
						c->node->port, c->src_qpn, c->peer->port, c->dst_qpn,
						(unsigned long long)((c->peer->area_len - c->node->payload) >> 20));
				}
			}
			break;
		}
		uint64_t seq = c->rq_adv + 1;
		cred_store(c, seq, RDMANY_CRED(seq, e->off, e->cap));
		c->rq_adv++;
		c->stall_since_ns = 0;
	}
	if (!c->eager_max || c->state != C_UP || !c->last_cap || c->rq_adv < c->rq_posted)
		return;
	if (c->node->eager_bytes && c->last_cap > c->node->eager_bytes)
		return;                         /* large receives wait for their own credit and land where posted */
	while (c->rq_adv - c->rq_posted < c->eager_max && c->rq_adv - c->rq_done < RDMANY_RING_LEN &&
	       c->rq_adv - c->rq_done < c->rq_cap) {
		struct rdmany_rq_entry *e = &c->rq[c->rq_adv % c->rq_cap];
		size_t alen = ((size_t)c->last_cap + RDMANY_CRED_UNIT - 1) & ~(size_t)(RDMANY_CRED_UNIT - 1);
		struct rdmany_peer *p = c->peer;
		if (!alen)
			alen = RDMANY_CRED_UNIT;
		spin_lock(&p->lock);
		/* the pair's budget: every channel toward the peer draws its eager credits from it, so that memory held
		 * ahead of the application grows with the traffic, not with the number of queue pairs */
		int64_t off = p->eager_held + alen <= c->node->eager_pair ? alloc_get(&p->bounce, alen) : -1;
		if (off >= 0) {
			p->eager_held += alen;
			if (p->eager_held > p->st_eager_max)
				p->st_eager_max = p->eager_held;
			if ((uint64_t)off + alen - c->node->payload > p->st_bounce_hwm)
				p->st_bounce_hwm = (uint64_t)off + alen - c->node->payload;
		}
		spin_unlock(&p->lock);
		if (off < 0)
			break;
		memset(e, 0, sizeof(*e));
		e->eager = 1;
		e->eoff = (uint64_t)off;
		e->ealen = (uint32_t)alen;
		e->ecap = c->last_cap;
		uint64_t seq = c->rq_adv + 1;
		cred_store(c, seq, RDMANY_CRED(seq, e->eoff, (uint64_t)e->ecap | RDMANY_CRED_EAGER));
		if (c->prof)
			c->prof->eager_n++;
		c->rq_adv++;
	}
}

static int chan_post_recv(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov, uint64_t cookie,
			  void *region, size_t region_len, const uint32_t *keys, int dead)
{
	if (c->state == C_DEAD)
		return -EPIPE;
	if (niov < 0 || niov > RDMANY_MAX_IOV)
		return -EINVAL;
	if (c->rq_posted - c->rq_done >= c->rq_cap)
		return -ENOBUFS;
	if (c->state == C_INIT)
		chan_slow_locked(c, 0);
	struct rdmany_rq_entry *e = &c->rq[c->rq_posted % c->rq_cap];
	int was_eager = c->rq_posted < c->rq_adv;      /* an eager credit is out for this sequence */
	if (!was_eager)
		memset(e, 0, sizeof(*e));
	e->cookie = cookie;
	e->niov = niov;
	memcpy(e->iov, iov, sizeof(*iov) * (size_t)niov);
	e->region = region;
	e->region_len = region_len;
	for (int i = 0; i < niov; i++)
		e->keys[i] = keys ? keys[i] : 0;
	e->dead = (uint8_t)dead;
	e->posted = 1;
	e->want = rx_capacity(iov, niov);
	c->last_cap = eager_capacity(c, e->want);
	c->rq_posted++;
	if (was_eager) {
		if (e->want == e->ecap) {
			e->off = e->eoff;               /* the eager credit is exactly this receive */
			e->cap = e->ecap;
			e->placed = 1;
		} else if (!chan_session_now(c) || !upgrade(c, e, c->rq_posted)) {
			/* (its posted form is placed and offered only toward the binding's session, as in advertise) */
			e->upgrade = 1;
			c->upgrades++;
		}
	}
	if (!c->node->lazy_credits || c->eager_max)
		advertise(c);
	/* A large receive over a link served in software (no eager credit covers it): its credit is not
	 * left to this host's next poll or to the helper thread's next period. The peer's message is long
	 * and cannot start before it; and with several links, a credit may otherwise sit behind a send of
	 * this thread that is blocked on another link (JACCL on two cables: 4 MiB collectives of 2.2 ms
	 * instead of 0.7, measured). */
	if ((c->node->ep->info.caps & RDMANY_CAP_PROGRESS) && c->node->eager_bytes && e->want > c->node->eager_bytes)
		rdmany_progress(c->node->ep, 1);
	return 0;
}

int rdmany_chan_post_recv(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov, uint64_t cookie,
		       void *region, size_t region_len, const uint32_t *keys)
{
	return chan_post_recv(c, iov, niov, cookie, region, region_len, keys, 0);
}

int rdmany_chan_post_recv_dead(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov, uint64_t cookie)
{
	return chan_post_recv(c, iov, niov, cookie, NULL, 0, NULL, 1);  /* no region: never placed in caller memory */
}

void rdmany_chan_forget_recv(struct rdmany_chan *c, uint32_t lkey)
{
	for (uint64_t seq = c->rq_done; seq < c->rq_posted; seq++) {
		struct rdmany_rq_entry *e = &c->rq[seq % c->rq_cap];
		if (!e->dead && !rdmany_keys_name(e->keys, e->niov, lkey))
			continue;
		e->dead = 1;
		/* its place in the region closes, if the mapping's removal did not close it already
		 * (rdmany_node_forget_region, which runs first), and it is never placed there later */
		place_close(c, e);
		e->region = NULL;
		e->region_len = 0;
	}
}

static void copy_out(const uint8_t *src, const struct rdmany_rq_entry *e, size_t len)
{
	for (int i = 0; i < e->niov && len; i++) {
		size_t n = e->iov[i].len < len ? e->iov[i].len : len;
		memcpy(e->iov[i].base, src, n);
		src += n;
		len -= n;
	}
}

/* chan_next on a dead channel: the next of the messages that had arrived whole when it died (chan_dead, drain_to),
 * else -EPIPE. Its record was valid then and stays so: the peer writes a ring entry again only with a credit for a
 * later lap, which it never had. Not once the area was cleared (a new process of the peer's: it may hold zeros). */
static int chan_next_dead(struct rdmany_chan *c, uint64_t *rec, const uint8_t **slotp)
{
	if (c->rq_done >= c->drain_to || !c->r_slot || chan_area_cleared(c))
		return -EPIPE;
	uint64_t seq = c->rq_done + 1;
	const uint8_t *slot = c->r_slot + RDMANY_CH_REC + RDMANY_REC_STRIDE * (seq % RDMANY_RING_LEN);
	uint64_t v = rdmany_load64(slot);
	if (!(v & RDMANY_REC_VALID) || RDMANY_REC_SEQ(v) != (seq & RDMANY_REC_SEQ_MASK))
		return -EPIPE;
	*rec = v;
	*slotp = slot;
	return 1;
}

/* The channel's next record, once it has come: 1 with *rec (read twice alike) and *slotp its place in the ring (its
 * tail beside it), 0 not yet, -EPIPE dead. The set-up steps, the credits still to publish and, when nothing has come,
 * the look at the peer (chan_idle) are taken here, for rdmany_chan_poll_recv, rdmany_chan_peek and rdmany_chan_take alike. */
static int chan_next(struct rdmany_chan *c, uint64_t *rec, const uint8_t **slotp)
{
	if (__builtin_expect(c->node->qos, 0))
		thread_qos(c->node->qos);
	rdmany_progress(c->node->ep, 1);
	if (__builtin_expect(c->state != C_UP, 0)) {
		if (c->state == C_DEAD)
			return chan_next_dead(c, rec, slotp);
		chan_slow_locked(c, 0);
		if (c->state == C_DEAD)
			return -EPIPE;
		if (c->state >= C_OPEN)
			advertise(c);
		if (c->state != C_UP)
			return 0;
	}
	if (c->rq_adv < c->rq_posted || c->upgrades)
		advertise(c);
	if (c->rq_done == c->rq_adv) {
		if (c->prof)
			c->prof->poll_empty++;
		chan_idle(c);
		return c->state == C_DEAD ? -EPIPE : 0;
	}
	uint64_t seq = c->rq_done + 1;
	const uint8_t *slot = c->r_slot + RDMANY_CH_REC + RDMANY_REC_STRIDE * (seq % RDMANY_RING_LEN);
	uint64_t v = rdmany_load64(slot);
	if (!(v & RDMANY_REC_VALID) || RDMANY_REC_SEQ(v) != (seq & RDMANY_REC_SEQ_MASK)) {
		if (c->prof)
			c->prof->poll_empty++;
		chan_idle(c);
		return c->state == C_DEAD ? -EPIPE : 0;
	}
	if (rdmany_load64(slot) != v)
		return 0;
	*rec = v;
	*slotp = slot;
	return 1;
}

static int chan_consume(struct rdmany_chan *c, struct rdmany_rq_entry *e, uint64_t v, const uint8_t *slot, struct rdmany_rx *rx);

int rdmany_chan_poll_recv(struct rdmany_chan *c, struct rdmany_rx *rx)
{
	const uint8_t *slot;
	uint64_t v;
	int rc = chan_next(c, &v, &slot);

	if (rc != 1)
		return rc;
	struct rdmany_rq_entry *e = &c->rq[c->rq_done % c->rq_cap];
	if (!e->posted || e->shared)
		return c->state == C_DEAD ? -EPIPE : 0;   /* arrived on an eager credit: it waits for the application's
							  * receive (a shared channel's messages are taken by
							  * rdmany_chan_take alone); on a dead channel nothing more is */
	return chan_consume(c, e, v, slot, rx);
}

int rdmany_chan_peek(struct rdmany_chan *c, uint32_t *len, int *len_error)
{
	const uint8_t *slot;
	uint64_t v;
	int rc = chan_next(c, &v, &slot);

	if (rc != 1)
		return rc;
	if (!c->rq[c->rq_done % c->rq_cap].shared)
		return c->state == C_DEAD ? -EPIPE : 0;   /* (not a shared channel's: nothing for this call) */
	*len = RDMANY_REC_LEN(v);
	*len_error = (v & RDMANY_REC_LEN_ERROR) != 0;
	return 1;
}

int rdmany_chan_take(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov, uint64_t cookie, int dead, struct rdmany_rx *rx)
{
	const uint8_t *slot;
	uint64_t v;
	int rc;

	if (niov < 0 || niov > RDMANY_MAX_IOV)
		return -EINVAL;
	if ((rc = chan_next(c, &v, &slot)) != 1)
		return rc;
	struct rdmany_rq_entry *e = &c->rq[c->rq_done % c->rq_cap];
	if (!e->shared)
		return c->state == C_DEAD ? -EPIPE : 0;
	/* the receive chosen now: the entry carries it from here as a posted receive would (its extent is the
	 * credit's, in the arena: never a direct placement) */
	e->cookie = cookie;
	e->niov = niov;
	if (niov)
		memcpy(e->iov, iov, sizeof(*iov) * (size_t)niov);
	e->want = rx_capacity(iov, niov);
	e->region = NULL;
	e->region_len = 0;
	e->dead = (uint8_t)(dead != 0);         /* its memory was deregistered: nothing is copied (RDMANY_RX_DEAD) */
	return chan_consume(c, e, v, slot, rx);
}

unsigned rdmany_chan_offer(struct rdmany_chan *c, unsigned want, uint32_t cap)
{
	if (!(c->flags & RDMANY_CHAN_SHARED) || c->state == C_DEAD)
		return (unsigned)(c->rq_posted - c->rq_done);
	if (want > c->rq_cap)
		want = c->rq_cap;
	if (want > RDMANY_RING_LEN)
		want = RDMANY_RING_LEN;
	while (c->rq_posted - c->rq_done < want) {
		struct rdmany_rq_entry *e = &c->rq[c->rq_posted % c->rq_cap];

		memset(e, 0, sizeof(*e));
		e->shared = 1;
		e->posted = 1;
		e->want = cap;
		c->rq_posted++;
	}
	if (c->state == C_INIT)
		chan_slow_locked(c, 0);
	if (c->state >= C_OPEN && c->state != C_DEAD && (c->rq_adv < c->rq_posted || c->upgrades))
		advertise(c);
	return (unsigned)(c->rq_posted - c->rq_done);
}

/* Has the back end cleared the receive area since the channel came up (a new process of the peer's: backend.h,
 * rx_clears)? Its loads of the area before this call are ordered before the count's (the acquire fence): unchanged,
 * what they read is what this channel's peer process wrote; changed, they may hold zeros or the next process's bytes. */
static inline int chan_area_cleared(const struct rdmany_chan *c)
{
	if (!c->node->rx_clears)
		return 0;
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	return __atomic_load_n(c->node->rx_clears, __ATOMIC_RELAXED) != c->clears;
}

/* The message of record v, the channel's next (its tail beside it at slot), goes into the receive of entry e (posted, or
 * chosen at the take). 1 with *rx, or -EPIPE (the record breaks the channel's rules, or the area was cleared under it).
 * A record of the peer's earlier process whose successor said hello while it was read or copied (the back end clears
 * the area then: backend_link.c, tb_clear_area) is not delivered: what was read of its tail and its payload may be
 * zeros or the successor's. The channel ends there and the receive is flushed; it belonged to a process that is
 * gone. One acquire fence and one load per message (rv-arena-clear-race). */
static int chan_consume(struct rdmany_chan *c, struct rdmany_rq_entry *e, uint64_t v, const uint8_t *slot, struct rdmany_rx *rx)
{
	uint32_t len = RDMANY_REC_LEN(v);
	int by_eager = (v & RDMANY_REC_EAGER) != 0;
	uint64_t src_off = by_eager ? e->eoff : e->off;
	int write = 0;
	rx->cookie = e->cookie;
	rx->len = len;
	rx->status = 0;
	rx->flags = 0;
	rx->imm = 0;
	if (by_eager && !e->eager) {
		chan_broke(c, "a record on an eager credit that was never issued");
		return -EPIPE;
	}
	if (v & RDMANY_REC_IMM) {
		/* its tail, stored before the head just taken (acquire: the tail is seen with it); never read otherwise, so
		 * that a tail left from an earlier lap of the ring means nothing */
		uint64_t tail = rdmany_load64(slot + RDMANY_REC_TAIL);
		uint32_t tf = RDMANY_TAIL_FLAGS(tail);
		if (tf & ~RDMANY_TAIL_KNOWN) {
			chan_broke(c, "a record this release does not know (tail flags it does not know)");
			return -EPIPE;
		}
		rx->flags = RDMANY_RX_IMM;
		rx->imm = RDMANY_TAIL_IMM(tail);
		if (tf & RDMANY_TAIL_WRITE) {
			/* A write with immediate: the peer writes this record freely, so only a write the back end
			 * applied for this queue pair, whole, before it (the same stream, in order) makes it one; its
			 * length is the write's, never the record's. None, one of another session, or another length:
			 * the channel ends */
			const struct rdmany_rma_ops *ro = c->node->ops->rma;
			uint32_t wlen = 0;
			int r = ro ? ro->wimm_pop(c->node->ep, c->src_qpn, c->rma_session, &wlen) : 0;
			if (r != 1) {
				chan_broke(c, r == -1 ? "a request of the peer's was refused" : r == -2 ?
					  "a write with immediate applied in another session of the peer's" :
					  "a write with immediate that no write of the peer's preceded");
				return -EPIPE;
			}
			if ((v & RDMANY_REC_LEN_ERROR) || len != wlen) {
				chan_broke(c, "a write with immediate whose record's length is not the length the write "
					  "applied");
				return -EPIPE;
			}
			rx->flags |= RDMANY_RX_WRITE;
			rx->len = wlen;
			write = 1;
		}
	}
	if (by_eager && c->prof)
		c->prof->eager_used++;
	if (write) {
		/* its data went where its key named, nothing comes into the receive (of no buffer too: no capacity check) */
	} else if (e->dead) {
		rx->status = RDMANY_RX_DEAD;       /* its memory was deregistered: nothing of the message is stored */
	} else if (v & RDMANY_REC_LEN_ERROR) {
		rx->status = RDMANY_RX_LEN_ERROR;
	} else if (len > (by_eager ? e->ecap : e->cap)) {
		chan_broke(c, "a record longer than its credit");
		return -EPIPE;
	} else if (len > e->want) {
		rx->status = RDMANY_RX_LEN_ERROR;  /* it fitted the eager credit, not the receive posted later */
	} else if (by_eager || !e->direct) {
		uint64_t pt = c->prof ? prof_ticks() : 0;
#ifdef RDMANY_TESTING
		if (c->node->test_consume_nap_ms > 0) {
			struct timespec nap = { c->node->test_consume_nap_ms / 1000, c->node->test_consume_nap_ms % 1000 * 1000000L };
			c->node->test_consume_nap_ms = 0;       /* once */
			nanosleep(&nap, NULL);
		}
#endif
		copy_out(c->peer->area + src_off, e, len);
		if (c->prof)
			c->prof->row[prof_class(len)].rx_copy += prof_ticks() - pt;
		c->stats.rx_bounce++;
	} else {
		c->stats.rx_direct++;
	}
	if (chan_area_cleared(c)) {
		chan_broke(c, "the peer's process changed while its message was taken (its receive area was cleared)");
		return -EPIPE;
	}
	if (c->prof) {
		c->prof->row[prof_class(len)].rx_n++;
		c->prof->poll_hit++;
	}
	bounce_release(c, e);
	c->rq_done++;
	if (c->state == C_DEAD) {
		/* taken after the channel died (chan_next_dead): nothing goes to the peer, whose window may be gone */
		c->stats.rx_msgs++;
		c->stats.rx_bytes += len;
		return 1;
	}
	if (c->peer_acks)               /* a reliable queue pair at the other end: its send completes on this */
		rdmany_uc_store64(c->node->ep, c->l_slot + RDMANY_CH_TAKEN, c->rq_done);
	c->idle = 0;
	c->stats.rx_msgs++;
	c->stats.rx_bytes += len;
	if (c->rq_adv < c->rq_posted || c->eager_max)
		advertise(c);
	return 1;
}

void rdmany_chan_stop(struct rdmany_chan *c, int drain)
{
	if (c->state != C_DEAD)
		chan_dead(c, "its queue pair failed");
	if (!drain) {
		for (uint64_t i = c->rq_done; i < c->drain_to && i < c->rq_adv; i++)
			place_close(c, &c->rq[i % c->rq_cap]);
		c->drain_to = c->rq_done;
	}
}

int rdmany_chan_flush_recv(struct rdmany_chan *c, uint64_t *cookie)
{
	if (c->state != C_DEAD)
		chan_dead(c, "flushed by the caller");
	/* a shared channel's unbound credits hold no receive of the caller's: given back without a cookie */
	while (c->rq_done < c->rq_posted && c->rq[c->rq_done % c->rq_cap].shared) {
		if (c->rq_done < c->rq_adv)
			bounce_release(c, &c->rq[c->rq_done % c->rq_cap]);
		c->rq_done++;
		if (c->rq_adv < c->rq_done)
			c->rq_adv = c->rq_done;
	}
	if (c->rq_done == c->rq_posted)
		return 0;
	struct rdmany_rq_entry *e = &c->rq[c->rq_done % c->rq_cap];
	*cookie = e->cookie;
	if (c->rq_done < c->rq_adv)
		bounce_release(c, e);
	c->rq_done++;
	if (c->rq_adv < c->rq_done)
		c->rq_adv = c->rq_done;
	return 1;
}

static int chan_send(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov, int imm_on, uint32_t imm,
		     struct rdmany_rma_req *write);

int rdmany_chan_send(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov)
{
	return chan_send(c, iov, niov, 0, 0, NULL);
}

int rdmany_chan_send_imm(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov, uint32_t imm)
{
	return chan_send(c, iov, niov, 1, imm, NULL);
}

int rdmany_chan_write_imm(struct rdmany_chan *c, struct rdmany_rma_req *w, uint32_t imm)
{
	return chan_send(c, NULL, 0, 1, imm, w);
}

/* A message. With imm_on its record carries `imm` in its tail; with `write` too (a write with immediate) the write goes
 * first, through the back end, once the message's credit is known (a send that waits for a credit sends nothing), and
 * the message has no payload: its record says RDMANY_TAIL_WRITE and the write's length, and the peer applies the write
 * before the record (one stream, in order). */
static int chan_send(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov, int imm_on, uint32_t imm,
		     struct rdmany_rma_req *write)
{
	if (__builtin_expect(c->node->qos, 0))
		thread_qos(c->node->qos);
	/* no commit here: a credit stored just before (post a receive, then
	 * send: JACCL's order) leaves together with this message */
	rdmany_progress(c->node->ep, 0);
	if (__builtin_expect(c->state != C_UP, 0)) {
		if (c->state == C_DEAD)
			return -EPIPE;
		chan_slow_locked(c, 0);
		if (c->state != C_UP)
			return c->state == C_DEAD ? -EPIPE : -EAGAIN;
	}
	if (chan_closed_at_post(c))     /* a credit of a peer that closed is no credit */
		return -EPIPE;
	struct rdmany_peer *p = c->peer;
	struct rdmany_link_ep *ep = c->node->ep;
	uint64_t seq = c->tx_seq + 1;
	const uint8_t *slot = c->r_slot + RDMANY_CH_CRED + 8 * (seq % RDMANY_RING_LEN);
	uint64_t v = rdmany_load64(slot);
	if (!(v & RDMANY_CRED_VALID) || RDMANY_CRED_SEQ(v) != (seq & RDMANY_CRED_SEQ_MASK)) {
		c->stats.tx_nocredit++;
		if (c->prof && !c->prof->wait_since)
			c->prof->wait_since = prof_ticks();
		chan_idle(c);
		return c->state == C_DEAD ? -EPIPE : -EAGAIN;
	}
	if (rdmany_load64(slot) != v)
		return -EAGAIN;
	uint64_t off = RDMANY_CRED_OFF(v);
	uint32_t cap = RDMANY_CRED_CAP(v);
	int eager = (v & RDMANY_CRED_EAGER) != 0;
	size_t total = 0;
	for (int i = 0; i < niov && !write; i++)
		total += iov[i].len;
	if (eager && total > cap) {
		/* too small, but only a guess of the receiver: its posted form follows */
		c->stats.tx_nocredit++;
		if (c->prof && !c->prof->wait_since)
			c->prof->wait_since = prof_ticks();
		chan_idle(c);
		return c->state == C_DEAD ? -EPIPE : -EAGAIN;
	}
	if (off < p->peer_payload || off + cap > c->node->window) {
		chan_dead(c, "a credit outside the window");
		return -EPIPE;
	}
	uint8_t *rec = c->l_slot + RDMANY_CH_REC + RDMANY_REC_STRIDE * (seq % RDMANY_RING_LEN);
	if (total > cap) {
		rdmany_uc_store64(ep, rec, RDMANY_REC(seq, total > 0xFFFFFFFFu ? 0xFFFFFFFFu : total, RDMANY_REC_LEN_ERROR));
		c->tx_seq++;
		return -EMSGSIZE;
	}
	uint64_t rec_flags = eager ? RDMANY_REC_EAGER : 0;
	uint32_t tflags = write ? RDMANY_TAIL_WRITE : 0;
#ifdef RDMANY_TESTING
	if (!imm_on && chan_forge(c, FORGE_WRITE)) {
		imm_on = 1;                     /* a plain send's record that says "a write with immediate", none sent */
		tflags = RDMANY_TAIL_WRITE;
	}
	if (imm_on && chan_forge(c, FORGE_FLAGS))
		tflags = c->forge_val;
#endif
	if (imm_on)
		rec_flags |= RDMANY_REC_IMM;
	/* the units that carry the stores below, and a write with immediate's write, carry this channel's message (stage
	 * R2's count of a unit's losses against its queue pair's retry count: rdmany_tx_owner, link_over) */
	rdmany_tx_owner = c->own_idx;
	rdmany_tx_session = c->rma_session;
	if (write) {
		/* the write goes first: the peer applies it before the record, and keeps its length for the record */
		write->flags |= RDMANY_RMA_IMM;
		int rc = c->node->ops->rma ? c->node->ops->rma->post(ep, c->src_qpn, c->dst_qpn, write) : -EOPNOTSUPP;
		if (rc) {
			rdmany_tx_owner = 0;
			rdmany_tx_session = 0;
			return rc == -EAGAIN ? -EAGAIN : rc;
		}
		uint32_t rlen = write->total;
#ifdef RDMANY_TESTING
		if (chan_forge(c, FORGE_NOREC)) {
			rdmany_tx_owner = 0;
			rdmany_tx_session = 0;
			c->idle = 0;            /* the write leaves alone: no record, no credit used */
			return 0;
		}
		if (chan_forge(c, FORGE_LEN))
			rlen = c->forge_val;
#endif
		rdmany_uc_store64(ep, rec + RDMANY_REC_TAIL, RDMANY_TAIL(imm, tflags));
		rdmany_uc_store64(ep, rec, RDMANY_REC(seq, rlen, rec_flags));        /* the head commits the tail */
		rdmany_tx_owner = 0;
		rdmany_tx_session = 0;
		c->tx_seq++;
		c->idle = 0;
		c->stats.tx_msgs++;
		if (c->rq_adv < c->rq_posted)
			advertise(c);
		return 0;
	}
	uint8_t *dst = p->win_wc + (off - p->peer_payload);
	if (__builtin_expect(c->prof != NULL, 0)) {
		struct rdmany_prof_row *r = &c->prof->row[prof_class(total)];
		uint64_t t0 = prof_ticks();
		if (c->prof->wait_since) {
			r->tx_wait += t0 - c->prof->wait_since;
			r->tx_wait_n++;
			c->prof->wait_since = 0;
		}
		for (int i = 0; i < niov; i++) {
			rdmany_wc_copy(ep, dst, iov[i].base, iov[i].len);
			dst += iov[i].len;
		}
		uint64_t t1 = prof_ticks();
		rdmany_fence(ep);
		uint64_t t2 = prof_ticks();
		if (imm_on)
			rdmany_uc_store64(ep, rec + RDMANY_REC_TAIL, RDMANY_TAIL(imm, tflags));
		rdmany_uc_store64(ep, rec, RDMANY_REC(seq, total, rec_flags));
		r->tx_copy += t1 - t0;
		r->tx_fence += t2 - t1;
		r->tx_rec += prof_ticks() - t2;
		r->tx_n++;
	} else {
		for (int i = 0; i < niov; i++) {
#ifdef RDMANY_TESTING
			if (i == 1 && c->node->test_send_nap_ms > 0) {
				struct timespec nap = { c->node->test_send_nap_ms / 1000,
							c->node->test_send_nap_ms % 1000 * 1000000L };
				c->node->test_send_nap_ms = 0;  /* once */
				nanosleep(&nap, NULL);
			}
#endif
			rdmany_wc_copy(ep, dst, iov[i].base, iov[i].len);
			dst += iov[i].len;
		}
		rdmany_fence(ep);                  /* the payload is ordered before the record */
		if (imm_on)                     /* the tail, then the head: two stores in order, the head commits both */
			rdmany_uc_store64(ep, rec + RDMANY_REC_TAIL, RDMANY_TAIL(imm, tflags));
		rdmany_uc_store64(ep, rec, RDMANY_REC(seq, total, rec_flags));
	}
	rdmany_tx_owner = 0;
	rdmany_tx_session = 0;
	c->tx_seq++;
	c->idle = 0;
	c->stats.tx_msgs++;
	c->stats.tx_bytes += total;
	if (c->rq_adv < c->rq_posted)
		advertise(c);                   /* credits held back by RDMANY_LAZY_CREDITS */
	return 0;
}

/* ---- one-sided operations: the back end does them (backend.h, struct rdmany_rma_ops) ------------------- */

int rdmany_node_rma(const struct rdmany_node *n)
{
	return (n->ep->info.caps & RDMANY_CAP_RMA) && n->ops->rma;
}

int rdmany_node_atomic(const struct rdmany_node *n)
{
	return rdmany_node_rma(n) && (n->ep->info.caps & RDMANY_CAP_ATOMIC);
}

int rdmany_node_rma_key_add(struct rdmany_node *n, const struct rdmany_rma_key *k)
{
	return rdmany_node_rma(n) ? n->ops->rma->key_add(n->ep, k) : -EOPNOTSUPP;
}

int rdmany_node_rma_key_del(struct rdmany_node *n, uint32_t key)
{
	return rdmany_node_rma(n) ? n->ops->rma->key_del(n->ep, key) : 0;
}

void rdmany_node_rma_forget(struct rdmany_node *n, uint32_t lkey)
{
	if (rdmany_node_rma(n) && n->ops->rma->forget)
		n->ops->rma->forget(n->ep, lkey);
}

int rdmany_chan_rma_qp(struct rdmany_chan *c, struct rdmany_rma_qp *q)
{
	if (!rdmany_node_rma(c->node))
		return -EOPNOTSUPP;
	q->qpn = c->src_qpn;
	q->peer_qpn = c->dst_qpn;
	return c->node->ops->rma->qp_set(c->node->ep, q);
}

int rdmany_chan_rma_post(struct rdmany_chan *c, const struct rdmany_rma_req *r)
{
	static int bypass = -1;         /* tests only: RDMANY_TEST_RMA_BYPASS=1 sends without the channel being up, as
					 * a peer that is not this library would (the responder's checks must hold) */
	if (bypass < 0)
		bypass = env_long("RDMANY_TEST_RMA_BYPASS", 0) != 0;
	if (!rdmany_node_rma(c->node))
		return -EOPNOTSUPP;
	rdmany_progress(c->node->ep, 0);
	if (__builtin_expect(c->state != C_UP, 0) && !(bypass && c->state != C_DEAD)) {
		if (c->state == C_DEAD)
			return -EPIPE;
		chan_slow_locked(c, 0);
		if (c->state != C_UP)
			return c->state == C_DEAD ? -EPIPE : -EAGAIN;
	}
	if (!bypass && chan_closed_at_post(c))  /* a peer that closed applies nothing more */
		return -EPIPE;
	c->idle = 0;
	return c->node->ops->rma->post(c->node->ep, c->src_qpn, c->dst_qpn, r);
}

unsigned rdmany_node_rma_events(const struct rdmany_node *n)
{
	return rdmany_node_rma(n) ? n->ops->rma->events(n->ep) : 0;
}

void rdmany_chan_rma_state(struct rdmany_chan *c, struct rdmany_rma_state *st)
{
	memset(st, 0, sizeof(*st));
	if (rdmany_node_rma(c->node))
		c->node->ops->rma->state(c->node->ep, c->src_qpn, st);
}

/* For bench tools only: the write-combining mapping of the window toward the
 * channel's peer (it starts at the peer's payload base) and the size of the
 * peer's bounce arena as this side assumes it (its own). Stores made through it
 * land in the peer's bounce arena behind the library's back. */
int rdmany_chan_debug_window(struct rdmany_chan *c, void **wc_base, size_t *wc_len, size_t *peer_arena_len)
{
	if (c->state != C_UP || !c->peer->win_wc)
		return -EAGAIN;
	*wc_base = c->peer->win_wc;
	*wc_len = c->peer->win_wc_len;
	*peer_arena_len = c->peer->area_len - c->node->payload;
	return 0;
}

/* For bench tools only: this host's receive area for the channel's peer (the
 * peer's header page, the table it writes, then the bounce arena) and its bus
 * address. */
int rdmany_chan_debug_area(struct rdmany_chan *c, void **area, size_t *area_len, uint64_t *bus)
{
	*area = c->peer->area;
	*area_len = c->peer->area_len;
	*bus = c->peer->area_bus;
	return c->peer->area ? 0 : -EAGAIN;
}

#ifdef RDMANY_TESTING
/* Tests only, in the suite's own copy of the library (rdmany/engine/Makefile, RDMANY_TESTING; a library built to be used has
 * none of this): n bytes from src stored at window offset off toward the channel's peer, as the library's own stores
 * go, wherever the credits say or not (a peer that does not follow them), then committed. */
static int chan_debug_store(struct rdmany_chan *c, uint64_t lo, uint64_t hi, uint64_t off, const void *src, size_t n)
{
	struct rdmany_node *nd = c->node;
	struct rdmany_link_ep *ep = nd->ep;
	struct rdmany_peer *p = c->peer;

	if (__atomic_load_n(&p->state, __ATOMIC_RELAXED) != P_UP)
		return -EAGAIN;
	if (off < lo || n > hi || off > hi - n)
		return -EINVAL;
	/* a mapping of its own, of just that range: the writer need not know the peer's layout (a peer process that
	 * never learnt this end's header writes all the same) */
	uint8_t *wc = nd->ops->map_wc(ep, RDMANY_WINDOW_OFFSET(p->slot, nd->window_log2) + off, n);
	if (!wc)
		return -EIO;
	rdmany_wc_copy(ep, wc, src, n);
	rdmany_fence(ep);
	rdmany_progress(ep, 1);
	nd->ops->unmap(ep, wc, n);
	return 0;
}

int rdmany_chan_debug_store(struct rdmany_chan *c, uint64_t off, const void *src, size_t n)
{
	return chan_debug_store(c, RDMANY_BLOCK_SIZE, c->node->window, off, src, n);
}

int rdmany_chan_debug_store_header(struct rdmany_chan *c, uint64_t off, const void *src, size_t n)
{
	return chan_debug_store(c, 0, RDMANY_BLOCK_SIZE, off, src, n);
}
#endif
