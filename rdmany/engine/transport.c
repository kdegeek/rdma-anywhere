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
#define RDMANY_LAYOUT_OURS        (RDMANY_RING_LEN | (RDMANY_NCHAN << 8))   /* the header's layout word (RDMANY_HDR_LAYOUT) */

enum { P_NONE = 0, P_REGISTERED, P_UP };
enum { C_INIT = 0, C_OPEN, C_UP, C_DEAD };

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
	uint32_t want;        /* capacity of the posted receive */
	uint64_t eoff;        /* extent of the eager credit */
	uint32_t ealen, ecap;
	void *region;         /* the registered region that holds iov[0], or NULL */
	size_t region_len;
	uint64_t xh;          /* the backend's handle of the place of a direct placement (rx_open), until closed; 0: none */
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
	uint8_t *area;            /* my memory: the peer's outbound block, then the bounce arena */
	size_t area_len;
	unsigned area_log2;       /* size registered with the manager */
	uint64_t area_bus;
	uint8_t *win_uc;          /* the peer's memory: my outbound block */
	uint8_t *win_wc;          /* the peer's memory from RDMANY_BLOCK_SIZE up */
	size_t win_wc_len;
	uint64_t remote_session;  /* the peer's session as last learnt from its header; 0: none, or given up */
	unsigned epoch;           /* incremented when the peer is seen gone or its session changes */
	uint32_t gen[RDMANY_NCHAN + 1];
	struct rdmany_chan *chans[RDMANY_NCHAN + 1];
	uint64_t refused_session;  /* a session whose header has another version or layout (peer_header_ours); 0: none */
	char refused_why[160];     /* why, in the words a queue pair's failure is told with */
	atomic_flag lock;         /* allocators and regions */
	struct rdmany_alloc bounce, direct;
	struct rdmany_region regions[RDMANY_MAX_REGIONS];
	unsigned nregions;
	uint64_t next_ctl_ns;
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
	unsigned lslot, rslot, epoch, mgr_epoch;
	uint8_t *l_slot;          /* my slot in the peer's memory (stores only) */
	const uint8_t *r_slot;    /* the peer's slot in my memory (loads only) */
	uint32_t r_gen;
	uint64_t tx_seq;          /* messages sent */
	unsigned flags;           /* RDMANY_CHAN_* */
	int peer_acks;            /* the peer asked for RDMANY_CH_TAKEN */
	uint64_t taken;           /* the peer's RDMANY_CH_TAKEN as last read: never decreases */
	struct rdmany_rq_entry *rq;
	unsigned rq_cap;
	uint64_t rq_posted, rq_adv, rq_done;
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
	struct rdmany_ep *ep;
	const struct rdmany_backend_ops *ops;
	uint32_t port, cable_id, generation, link;
	unsigned window_log2, nslots, bounce_log2;
	uint64_t bounce_rotate;
	uint64_t window, bus_base;
	uint64_t session;
	int direct;
	size_t max_msg;
	unsigned connect_timeout_ms;
	int no_taken;             /* tests: behave as a library that does not acknowledge (RDMANY_TEST_NO_TAKEN=<port>) */
	uint32_t hdr_version;     /* the header's version and layout this library writes and accepts: RDMANY_HDR_VERSION_VALUE */
	uint32_t hdr_layout;      /* and RDMANY_LAYOUT_OURS (tests: RDMANY_TEST_HDR_VERSION, RDMANY_TEST_HDR_LAYOUT) */
	long slow_check_ms;
	int lazy_credits;
	unsigned eager;           /* RDMANY_EAGER */
	size_t eager_bytes;       /* RDMANY_EAGER_MAX_BYTES, 0: no limit */
	int prof;                 /* RDMANY_PROF */
	int qos;                  /* RDMANY_QOS: 0 leave, 1 user-interactive, 2 user-initiated, 3 background */
	int detached;
	unsigned mgr_epoch;       /* incremented when the manager is seen to have restarted (as struct rdmany_peer's epoch) */
	struct rdmany_node *next_open;     /* the list of open nodes, detached at exit (node_track); under g_nodes_lock */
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
struct rdmany_ep *rdmany_node_debug_ep(struct rdmany_node *n)
{
	return n->ep;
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

	p->area_len = (size_t)1 << n->bounce_log2;
	if (caps & RDMANY_CAP_CHOOSE_BUS) {
		/* The whole window range is this slot's in bus space; only the block,
		 * the bounce arena and direct mappings are ever mapped in it. */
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
	if (p->area_bus & (align - 1)) {
		fprintf(stderr, "rdmany: receive area at bus 0x%llx is not aligned to 0x%zx\n",
			(unsigned long long)p->area_bus, align);
		return -EINVAL;
	}
	rc = alloc_init(&p->bounce, RDMANY_BLOCK_SIZE, p->area_len);
	if (!rc && n->bounce_rotate)
		p->bounce.rotate = n->bounce_rotate;
	if (rc)
		return rc;
	if ((rc = alloc_init(&p->direct, n->direct ? p->area_len : 0, n->direct ? n->window : 0)))
		return rc;
	if ((rc = peer_register(p)))
		return rc;
	peer_set_state(p, P_REGISTERED);
	DBG("port %u: peer slot %u = port %u, area %zu bytes at bus 0x%llx", n->port, p->slot, p->port,
	    p->area_len, (unsigned long long)p->area_bus);
	return 0;
}

/* Write this host's header into the peer's memory. fresh: the peer may hold
 * a header of another session there, so the magic is cleared first. A
 * refresh stores the same values again and never shows an invalid header. */
static void write_header(struct rdmany_peer *p, int fresh)
{
	struct rdmany_node *n = p->node;
	struct rdmany_ep *ep = n->ep;
	uint8_t *h = p->win_uc;
	if (fresh)
		rdmany_uc_store32(ep, h + RDMANY_HDR_MAGIC, 0);
	rdmany_uc_store32(ep, h + RDMANY_HDR_VERSION, n->hdr_version);
	rdmany_uc_store64(ep, h + RDMANY_HDR_SESSION, n->session);
	rdmany_uc_store32(ep, h + RDMANY_HDR_STATE, RDMANY_STATE_READY);
	rdmany_uc_store32(ep, h + RDMANY_HDR_OWNER_PORT, n->port);
	rdmany_uc_store32(ep, h + RDMANY_HDR_PEER_PORT, p->port);
	rdmany_uc_store32(ep, h + RDMANY_HDR_LAYOUT, n->hdr_layout);
	rdmany_uc_store32(ep, h + RDMANY_HDR_FEATURES, RDMANY_FEAT_EAGER | (n->no_taken ? 0 : RDMANY_FEAT_TAKEN));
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
	const uint8_t *in = p->area;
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
	DBG("port %u: peer %u is gone (%s): its session %016llx is given up", p->node->port, p->port, why,
	    (unsigned long long)p->remote_session);
	/* Its header in my memory is void from now on: a process that was killed leaves a header that reads
	 * as alive, and a queue pair opened after this must not take it for the peer's. Only if the header is
	 * still that session's, and in one step: a new process's header may be landing, and is not to be
	 * touched. A peer that lives on (its link bounced, the manager dropped its registration) writes its
	 * header again once its window is back, after this moment, and is then learnt as a first sight. */
	{
		uint64_t gone = p->remote_session;
		__atomic_compare_exchange_n((uint64_t *)(void *)(p->area + RDMANY_HDR_SESSION), &gone, 0, 0,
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
static int peer_header_ours(struct rdmany_peer *p, uint64_t s, uint32_t version, uint32_t layout)
{
	struct rdmany_node *n = p->node;

	if (version == n->hdr_version && layout == n->hdr_layout)
		return 1;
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
	       rdmany_load32(p->area + RDMANY_HDR_MAGIC) == RDMANY_HDR_MAGIC_VALUE &&
	       rdmany_load64(p->area + RDMANY_HDR_SESSION) == p->refused_session;
}

/* A look at the peer's header that learns nothing, for an open that has brought the window up: a peer of another
 * release is said at once, even by a process that makes no queue pair. Node lock held. */
static void peer_check_header(struct rdmany_peer *p)
{
	const uint8_t *in = p->area;

	if (rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE)
		return;
	uint64_t s = rdmany_load64(in + RDMANY_HDR_SESSION);
	if (!s || rdmany_load32(in + RDMANY_HDR_STATE) != RDMANY_STATE_READY || rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE)
		return;
	peer_header_ours(p, s, rdmany_load32(in + RDMANY_HDR_VERSION), rdmany_load32(in + RDMANY_HDR_LAYOUT));
}

/* Learn or re-learn the peer's session from its header in my memory; give it up when the header says the peer is
 * gone. A header of another release is refused (peer_header_ours). Node lock held. */
static void peer_sync_session(struct rdmany_peer *p)
{
	const uint8_t *in = p->area;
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
	if (!p->remote_session) {
		if (state != RDMANY_STATE_READY)
			return;         /* a closed header is a process that left, not a sight of the peer */
		if (!peer_header_ours(p, s, version, layout))
			return;         /* refused: its session is not learnt, so no channel comes up toward it */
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
		if (!peer_header_ours(p, s, version, layout)) {
			/* with another release: the earlier process's channels die, and none comes up toward this one */
			peer_set_session(p, 0);
			peer_next_epoch(p);
			return;
		}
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
		p->win_wc_len = n->window - RDMANY_BLOCK_SIZE;
		p->win_wc = n->ops->map_wc(n->ep, base + RDMANY_BLOCK_SIZE, p->win_wc_len);
		if (!p->win_wc) {
			n->ops->unmap(n->ep, p->win_uc, RDMANY_BLOCK_SIZE);
			p->win_uc = NULL;
			return -EIO;
		}
	}
	write_header(p, 1);
	peer_set_state(p, P_UP);
	DBG("port %u: window toward port %u is up", n->port, p->port);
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
	n->bus_base = (uint64_t)strtoull(getenv("RDMANY_BUS_BASE") ? getenv("RDMANY_BUS_BASE") : "0", NULL, 0);
	if (!n->bus_base)
		n->bus_base = RDMANY_BUS_BASE_DEFAULT;
	n->direct = (n->ep->info.caps & RDMANY_CAP_MAP_USER) && (n->ep->info.caps & RDMANY_CAP_CHOOSE_BUS) &&
		    env_long("RDMANY_DIRECT", 1);
	n->bounce_log2 = (unsigned)env_long("RDMANY_BOUNCE_LOG2", n->window_log2 >= 18 ? n->window_log2 - 2 : 16);
	if (n->bounce_log2 < 16)
		n->bounce_log2 = 16;
	if (n->bounce_log2 > n->window_log2 || (n->direct && n->bounce_log2 >= n->window_log2))
		n->bounce_log2 = n->direct ? n->window_log2 - 1 : n->window_log2;
	n->connect_timeout_ms = (unsigned)env_long("RDMANY_CONNECT_TIMEOUT_MS", rdmany_connect_timeout_default_ms);
	n->no_taken = env_long("RDMANY_TEST_NO_TAKEN", 0) == (long)n->port && n->port;
	n->hdr_version = RDMANY_HDR_VERSION_VALUE;
	n->hdr_layout = RDMANY_LAYOUT_OURS;
	test_hdr_word("RDMANY_TEST_HDR_VERSION", n->port, &n->hdr_version);
	test_hdr_word("RDMANY_TEST_HDR_LAYOUT", n->port, &n->hdr_layout);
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
	size_t bounce_max = ((size_t)1 << n->bounce_log2) - RDMANY_BLOCK_SIZE;
	size_t direct_max = n->direct ? (size_t)(n->window - ((uint64_t)1 << n->bounce_log2)) : 0;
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
static void node_detach(struct rdmany_node *n)
{
	if (!n->ep || n->detached)
		return;
	n->detached = 1;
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
 * reported. */
static void nodes_detach_at_exit(void)
{
	int listed = lock_at_exit(&g_nodes_lock);

	for (struct rdmany_node *n = g_nodes; n; n = n->next_open) {
		int held = lock_at_exit(&n->lock);
		/* channels the application never closed: their profile is due now */
		if (n->prof && held)
			for (unsigned k = 0; k < n->nslots; k++)
				for (unsigned s = 1; s <= RDMANY_NCHAN; s++)
					if (n->peers[k].chans[s])
						prof_report(n->peers[k].chans[s]);
		node_detach(n);
		if (held)
			pthread_mutex_unlock(&n->lock);
	}
	if (listed)
		pthread_mutex_unlock(&g_nodes_lock);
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

void rdmany_node_close(struct rdmany_node *n)
{
	if (!n)
		return;
	node_track(n, 0);
	if (n->ep) {
		node_detach(n);
		for (unsigned k = 0; k < n->nslots; k++) {
			struct rdmany_peer *p = &n->peers[k];
			if (p->win_uc)
				n->ops->unmap(n->ep, p->win_uc, RDMANY_BLOCK_SIZE);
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
		if (p->regions[i].va == va && p->regions[i].len == len)
			return p->regions[i].off;
	if (((uintptr_t)va & (page - 1)) || (len & (page - 1)) || !len || p->nregions == RDMANY_MAX_REGIONS)
		return -1;
	struct rdmany_region *r = &p->regions[p->nregions++];
	r->va = va;
	r->len = len;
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
			if (r->va != va || r->len != len)
				continue;
			if (r->off >= 0) {
				n->ops->rx_unmap_user(n->ep, va, len, p->area_bus + (uint64_t)r->off);
				alloc_put(&p->direct, (uint64_t)r->off, len);
			}
			*r = p->regions[--p->nregions];
			break;
		}
		spin_unlock(&p->lock);
	}
}

/* ---- channels ----------------------------------------------------------------- */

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

/* A dead channel takes nothing more: the places of its receives close at once, not when they are flushed. */
static void chan_dead(struct rdmany_chan *c, const char *why)
{
	if (c->state != C_DEAD) {
		DBG("port %u: channel qp %u -> port %u qp %u is dead: %s", c->node->port, c->src_qpn,
		    c->peer->port, c->dst_qpn, why);
		for (uint64_t i = c->rq_done; i < c->rq_adv; i++)
			place_close(c, &c->rq[i % c->rq_cap]);
	}
	c->state = C_DEAD;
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

/* Set-up steps of a channel. Node lock held. */
static void chan_slow(struct rdmany_chan *c, int force)
{
	struct rdmany_peer *p = c->peer;
	struct rdmany_ep *ep = c->node->ep;

	if (c->state == C_DEAD || c->state == C_UP)
		return;
	if (c->mgr_epoch != c->node->mgr_epoch) {
		chan_dead(c, "the manager restarted");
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
	if (c->state == C_INIT) {
		uint8_t *s = p->win_uc + (size_t)c->lslot * RDMANY_SLOT_SIZE;
		rdmany_uc_store32(ep, s + RDMANY_CH_STATE, 0);
		for (unsigned i = 0; i < RDMANY_RING_LEN; i++) {
			rdmany_uc_store64(ep, s + RDMANY_CH_REC + 8 * i, 0);
			rdmany_uc_store64(ep, s + RDMANY_CH_CRED + 8 * i, 0);
		}
		rdmany_uc_store32(ep, s + RDMANY_CH_FLAGS, (c->flags & RDMANY_CHAN_ACKED) ? RDMANY_CHF_ACK : 0);
		rdmany_uc_store64(ep, s + RDMANY_CH_TAKEN, 0);
		rdmany_uc_store32(ep, s + RDMANY_CH_GEN, ++p->gen[c->lslot]);
		rdmany_uc_store32(ep, s + RDMANY_CH_SRC_QPN, c->src_qpn);
		rdmany_uc_store32(ep, s + RDMANY_CH_DST_QPN, c->dst_qpn);
		rdmany_uc_store32(ep, s + RDMANY_CH_STATE, RDMANY_CH_OPEN);
		c->l_slot = s;
		c->state = C_OPEN;
	}
	if (c->state == C_OPEN) {
		const uint8_t *in = p->area;
		if (rdmany_load32(in + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE ||
		    rdmany_load32(in + RDMANY_HDR_STATE) != RDMANY_STATE_READY)
			return;
		/* The peer's header may have arrived after the look above (clearing
		 * the rings of the slot takes 248 uncached stores): learn its session
		 * before the channel is up, or the first idle poll compares the
		 * header with a session of 0 and declares the peer restarted. */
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
		for (unsigned r = 1; r <= RDMANY_NCHAN; r++) {
			const uint8_t *s = in + (size_t)r * RDMANY_SLOT_SIZE;
			if (rdmany_load32(s + RDMANY_CH_STATE) == RDMANY_CH_OPEN &&
			    rdmany_load32(s + RDMANY_CH_SRC_QPN) == c->dst_qpn &&
			    rdmany_load32(s + RDMANY_CH_DST_QPN) == c->src_qpn) {
				c->rslot = r;
				c->r_slot = s;
				c->r_gen = rdmany_load32(s + RDMANY_CH_GEN);
				c->peer_acks = !c->node->no_taken && (rdmany_load32(s + RDMANY_CH_FLAGS) & RDMANY_CHF_ACK) != 0;
				if ((c->flags & RDMANY_CHAN_ACKED) && !(rdmany_load32(in + RDMANY_HDR_FEATURES) & RDMANY_FEAT_TAKEN)) {
					/* a reliable queue pair's send succeeds only when the peer says it has the
					 * message: a library that cannot say so cannot be its peer */
					fprintf(stderr, "rdmany: port %u: queue pair %u is reliable and the library at "
						"port %u does not acknowledge messages (an older version): the queue pair "
						"fails\n", c->node->port, c->src_qpn, p->port);
					chan_dead(c, "the peer's library does not acknowledge");
					return;
				}
				c->state = C_UP;
				DBG("port %u: channel qp %u <-> port %u qp %u established (slots %u/%u)",
				    c->node->port, c->src_qpn, p->port, c->dst_qpn, c->lslot, r);
				break;
			}
		}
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
	return rdmany_load32(p->area + RDMANY_HDR_MAGIC) == RDMANY_HDR_MAGIC_VALUE &&
	       rdmany_load32(p->area + RDMANY_HDR_STATE) == RDMANY_STATE_CLOSED;
}

int rdmany_chan_peer_closed(const struct rdmany_chan *c)
{
	return c->state == C_DEAD && c->peer_closed;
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
	       rdmany_load32(p->area + RDMANY_HDR_MAGIC) != RDMANY_HDR_MAGIC_VALUE ||
	       rdmany_load32(p->area + RDMANY_HDR_STATE) != RDMANY_STATE_READY;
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
	const uint8_t *in = p->area;
	uint64_t known;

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
	c->eager_max = n->eager;
	c->src_qpn = src_qpn;
	c->dst_qpn = dst_qpn;
	c->flags = flags;
	pthread_mutex_lock(&n->lock);
	for (unsigned s = 1; s <= RDMANY_NCHAN; s++) {
		if (!p->chans[s]) {
			c->lslot = s;
			p->chans[s] = c;
			break;
		}
	}
	peer_sync_session(p);
	c->epoch = p->epoch;
	node_check_manager(n);
	c->mgr_epoch = n->mgr_epoch;
	pthread_mutex_unlock(&n->lock);
	if (!c->lslot) {
		free(c->prof);
		free(c->rq);
		free(c);
		return -ENOSPC;
	}
	uint64_t deadline = now_ns() + (uint64_t)n->connect_timeout_ms * 1000000ull;
	for (;;) {
		chan_slow_locked(c, 1);
		if (c->state != C_INIT)
			break;
		if (!n->connect_timeout_ms || now_ns() >= deadline)
			break;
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
	if ((e->direct || !e->alen) && !e->ealen)
		return;
	spin_lock(&c->peer->lock);
	if (!e->direct && e->alen)
		alloc_put(&c->peer->bounce, e->off, e->alen);
	if (e->ealen)
		alloc_put(&c->peer->bounce, e->eoff, e->ealen);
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
	pthread_mutex_lock(&n->lock);
	if (c->l_slot && c->peer->state == P_UP && c->epoch == c->peer->epoch)
		rdmany_uc_store32(n->ep, c->l_slot + RDMANY_CH_STATE, RDMANY_CH_CLOSED);
	for (uint64_t i = c->rq_done; i < c->rq_adv; i++)
		bounce_release(c, &c->rq[i % c->rq_cap]);
	c->peer->chans[c->lslot] = NULL;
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

void rdmany_chan_get_stats(const struct rdmany_chan *c, struct rdmany_stats *stats)
{
	*stats = c->stats;
}

/* Choose where the message of one posted receive lands. 1 placed, 0 not now. */
static int place(struct rdmany_chan *c, struct rdmany_rq_entry *e)
{
	struct rdmany_peer *p = c->peer;
	struct rdmany_node *n = c->node;
	size_t want = 0;
	int placed = 0;

	for (int i = 0; i < e->niov; i++)
		want += e->iov[i].len;
	spin_lock(&p->lock);
	if (n->direct && e->niov == 1 && e->region && want && !((uintptr_t)e->iov[0].base & (RDMANY_CRED_UNIT - 1))) {
		int64_t base = region_offset(p, e->region, e->region_len);
		uint64_t off = (uint64_t)base + (uint64_t)((uint8_t *)e->iov[0].base - (uint8_t *)e->region), h = 0;
		uint32_t cap = want > RDMANY_CRED_CAP_MAX ? RDMANY_CRED_CAP_MAX : (uint32_t)want;
		/* a backend that applies its peer's writes itself lets the peer write only the places it was offered
		 * (rx_open), each until its receive is done (bounce_release, chan_dead): opened before the credit leaves */
		place_close(c, e);              /* (none is open here: an entry is placed once) */
		if (base >= 0 && (!n->ops->rx_open || n->ops->rx_open(n->ep, p->area_bus + off, cap, &h) == 0)) {
			e->xh = h;
			e->direct = 1;
			e->off = off;
			e->cap = cap;
			e->alen = 0;
			placed = 1;
		}
	}
	if (!placed) {
		size_t arena = p->area_len - RDMANY_BLOCK_SIZE;
		size_t cap = want > arena ? arena : want;
		if (cap > RDMANY_CRED_CAP_MAX)
			cap = RDMANY_CRED_CAP_MAX & ~(size_t)(RDMANY_CRED_UNIT - 1);
		size_t alen = (cap + RDMANY_CRED_UNIT - 1) & ~(size_t)(RDMANY_CRED_UNIT - 1);
		if (!alen)
			alen = RDMANY_CRED_UNIT;
		int64_t off = alloc_get(&p->bounce, alen);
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
	rdmany_uc_store64(c->node->ep, c->l_slot + RDMANY_CH_CRED + 8 * (seq % RDMANY_RING_LEN), value);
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
	size_t arena = c->peer->area_len - RDMANY_BLOCK_SIZE;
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
		if (!place(c, e))
			return 0;               /* the arena is full: retried at the next poll */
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
		if (!e->placed && !place(c, e)) {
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
						"can be offered to its peer (port %u, queue pair %u): the memory this "
						"host receives into from that peer (%llu MiB, RDMANY_LINK_WINDOW_LOG2 on "
						"a cable) is taken by receives posted on other queue pairs. The peer's "
						"sends to this one wait until some of those complete.\n",
						c->node->port, c->src_qpn, c->peer->port, c->dst_qpn,
						(unsigned long long)(c->node->window >> 20));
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
	if (!(rdmany_load32(c->peer->area + RDMANY_HDR_FEATURES) & RDMANY_FEAT_EAGER))
		return;                         /* the peer's library does not know eager credits */
	while (c->rq_adv - c->rq_posted < c->eager_max && c->rq_adv - c->rq_done < RDMANY_RING_LEN &&
	       c->rq_adv - c->rq_done < c->rq_cap) {
		struct rdmany_rq_entry *e = &c->rq[c->rq_adv % c->rq_cap];
		size_t alen = ((size_t)c->last_cap + RDMANY_CRED_UNIT - 1) & ~(size_t)(RDMANY_CRED_UNIT - 1);
		spin_lock(&c->peer->lock);
		int64_t off = alloc_get(&c->peer->bounce, alen ? alen : RDMANY_CRED_UNIT);
		spin_unlock(&c->peer->lock);
		if (off < 0)
			break;
		memset(e, 0, sizeof(*e));
		e->eager = 1;
		e->eoff = (uint64_t)off;
		e->ealen = (uint32_t)(alen ? alen : RDMANY_CRED_UNIT);
		e->ecap = c->last_cap;
		uint64_t seq = c->rq_adv + 1;
		cred_store(c, seq, RDMANY_CRED(seq, e->eoff, (uint64_t)e->ecap | RDMANY_CRED_EAGER));
		if (c->prof)
			c->prof->eager_n++;
		c->rq_adv++;
	}
}

int rdmany_chan_post_recv(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov, uint64_t cookie,
		       void *region, size_t region_len)
{
	if (c->state == C_DEAD)
		return -EPIPE;
	if (niov < 1 || niov > RDMANY_MAX_IOV)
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
	e->posted = 1;
	e->want = rx_capacity(iov, niov);
	c->last_cap = eager_capacity(c, e->want);
	c->rq_posted++;
	if (was_eager) {
		if (e->want == e->ecap) {
			e->off = e->eoff;               /* the eager credit is exactly this receive */
			e->cap = e->ecap;
			e->placed = 1;
		} else if (!upgrade(c, e, c->rq_posted)) {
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

static void copy_out(const uint8_t *src, const struct rdmany_rq_entry *e, size_t len)
{
	for (int i = 0; i < e->niov && len; i++) {
		size_t n = e->iov[i].len < len ? e->iov[i].len : len;
		memcpy(e->iov[i].base, src, n);
		src += n;
		len -= n;
	}
}

int rdmany_chan_poll_recv(struct rdmany_chan *c, struct rdmany_rx *rx)
{
	if (__builtin_expect(c->node->qos, 0))
		thread_qos(c->node->qos);
	rdmany_progress(c->node->ep, 1);
	if (__builtin_expect(c->state != C_UP, 0)) {
		if (c->state == C_DEAD)
			return -EPIPE;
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
	const uint8_t *slot = c->r_slot + RDMANY_CH_REC + 8 * (seq % RDMANY_RING_LEN);
	uint64_t v = rdmany_load64(slot);
	if (!(v & RDMANY_REC_VALID) || RDMANY_REC_SEQ(v) != (seq & RDMANY_REC_SEQ_MASK)) {
		if (c->prof)
			c->prof->poll_empty++;
		chan_idle(c);
		return c->state == C_DEAD ? -EPIPE : 0;
	}
	if (rdmany_load64(slot) != v)
		return 0;
	struct rdmany_rq_entry *e = &c->rq[c->rq_done % c->rq_cap];
	if (!e->posted)
		return 0;               /* arrived on an eager credit: it waits for the application's receive */
	uint32_t len = RDMANY_REC_LEN(v);
	int by_eager = (v & RDMANY_REC_EAGER) != 0;
	uint64_t src_off = by_eager ? e->eoff : e->off;
	rx->cookie = e->cookie;
	rx->len = len;
	rx->status = 0;
	if (by_eager && !e->eager) {
		chan_dead(c, "a record on an eager credit that was never issued");
		return -EPIPE;
	}
	if (by_eager && c->prof)
		c->prof->eager_used++;
	if (v & RDMANY_REC_LEN_ERROR) {
		rx->status = RDMANY_RX_LEN_ERROR;
	} else if (len > (by_eager ? e->ecap : e->cap)) {
		chan_dead(c, "a record longer than its credit");
		return -EPIPE;
	} else if (len > e->want) {
		rx->status = RDMANY_RX_LEN_ERROR;  /* it fitted the eager credit, not the receive posted later */
	} else if (by_eager || !e->direct) {
		uint64_t pt = c->prof ? prof_ticks() : 0;
		copy_out(c->peer->area + src_off, e, len);
		if (c->prof)
			c->prof->row[prof_class(len)].rx_copy += prof_ticks() - pt;
		c->stats.rx_bounce++;
	} else {
		c->stats.rx_direct++;
	}
	if (c->prof) {
		c->prof->row[prof_class(len)].rx_n++;
		c->prof->poll_hit++;
	}
	bounce_release(c, e);
	c->rq_done++;
	if (c->peer_acks)               /* a reliable queue pair at the other end: its send completes on this */
		rdmany_uc_store64(c->node->ep, c->l_slot + RDMANY_CH_TAKEN, c->rq_done);
	c->idle = 0;
	c->stats.rx_msgs++;
	c->stats.rx_bytes += len;
	if (c->rq_adv < c->rq_posted || c->eager_max)
		advertise(c);
	return 1;
}

int rdmany_chan_flush_recv(struct rdmany_chan *c, uint64_t *cookie)
{
	if (c->state != C_DEAD)
		chan_dead(c, "flushed by the caller");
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

int rdmany_chan_send(struct rdmany_chan *c, const struct rdmany_iov *iov, int niov)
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
	struct rdmany_ep *ep = c->node->ep;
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
	for (int i = 0; i < niov; i++)
		total += iov[i].len;
	if (eager && total > cap) {
		/* too small, but only a guess of the receiver: its posted form follows */
		c->stats.tx_nocredit++;
		if (c->prof && !c->prof->wait_since)
			c->prof->wait_since = prof_ticks();
		chan_idle(c);
		return c->state == C_DEAD ? -EPIPE : -EAGAIN;
	}
	if (off < RDMANY_BLOCK_SIZE || off + cap > c->node->window) {
		chan_dead(c, "a credit outside the window");
		return -EPIPE;
	}
	uint8_t *rec = c->l_slot + RDMANY_CH_REC + 8 * (seq % RDMANY_RING_LEN);
	if (total > cap) {
		rdmany_uc_store64(ep, rec, RDMANY_REC(seq, total > 0xFFFFFFFFu ? 0xFFFFFFFFu : total, RDMANY_REC_LEN_ERROR));
		c->tx_seq++;
		return -EMSGSIZE;
	}
	uint8_t *dst = p->win_wc + (off - RDMANY_BLOCK_SIZE);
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
		rdmany_uc_store64(ep, rec, RDMANY_REC(seq, total, eager ? RDMANY_REC_EAGER : 0));
		r->tx_copy += t1 - t0;
		r->tx_fence += t2 - t1;
		r->tx_rec += prof_ticks() - t2;
		r->tx_n++;
	} else {
		for (int i = 0; i < niov; i++) {
			rdmany_wc_copy(ep, dst, iov[i].base, iov[i].len);
			dst += iov[i].len;
		}
		rdmany_fence(ep);                  /* the payload is ordered before the record */
		rdmany_uc_store64(ep, rec, RDMANY_REC(seq, total, eager ? RDMANY_REC_EAGER : 0));
	}
	c->tx_seq++;
	c->idle = 0;
	c->stats.tx_msgs++;
	c->stats.tx_bytes += total;
	if (c->rq_adv < c->rq_posted)
		advertise(c);                   /* credits held back by RDMANY_LAZY_CREDITS */
	return 0;
}

/* For bench tools only: the write-combining mapping of the window toward the
 * channel's peer (it starts at window offset RDMANY_BLOCK_SIZE) and the size of
 * the peer's area as this side assumes it (its own area size). Stores made
 * through it land in the peer's bounce arena behind the library's back. */
int rdmany_chan_debug_window(struct rdmany_chan *c, void **wc_base, size_t *wc_len, size_t *peer_area_len)
{
	if (c->state != C_UP || !c->peer->win_wc)
		return -EAGAIN;
	*wc_base = c->peer->win_wc;
	*wc_len = c->peer->win_wc_len;
	*peer_area_len = c->peer->area_len;
	return 0;
}

/* For bench tools only: this host's receive area for the channel's peer (the
 * peer's outbound block, then the bounce arena) and its bus address. */
int rdmany_chan_debug_area(struct rdmany_chan *c, void **area, size_t *area_len, uint64_t *bus)
{
	*area = c->peer->area;
	*area_len = c->peer->area_len;
	*bus = c->peer->area_bus;
	return c->peer->area ? 0 : -EAGAIN;
}

/* Tests only: n bytes from src stored at window offset off toward the channel's peer, as the library's own stores
 * go, wherever the credits say or not (a peer that does not follow them), then committed. */
int rdmany_chan_debug_store(struct rdmany_chan *c, uint64_t off, const void *src, size_t n)
{
	struct rdmany_ep *ep = c->node->ep;
	uint8_t *wc = __atomic_load_n(&c->peer->win_wc, __ATOMIC_ACQUIRE);

	if (!wc)
		return -EAGAIN;
	if (off < RDMANY_BLOCK_SIZE || n > c->node->window || off > c->node->window - n)
		return -EINVAL;
	rdmany_wc_copy(ep, wc + (off - RDMANY_BLOCK_SIZE), src, n);
	rdmany_fence(ep);
	rdmany_progress(ep, 1);
	return 0;
}
