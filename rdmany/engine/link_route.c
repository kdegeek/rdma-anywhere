// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * link_route.c - a frame link (rdmany/link.h) to any node of a set of
 * hosts joined by cables, through the hosts in between.
 *
 * The direct-cable backend (backend_link.c) knows one peer per link. Here a
 * link is virtual: (one of this host's cables, a far node). Its bursts carry
 * the destination and the source node in the burst header (rdmany/wire.h);
 * a node that reads a burst for another node passes it on, out of its other
 * cable. The backend above is unchanged: its hello exchange, sequence numbers,
 * acknowledgements and window run end to end over the virtual link, through
 * the relays, which look at burst headers only. the engine's design notes,
 * section 15; rdmany/link_route.h for the environment and the names.
 *
 * One process is one node and holds every cable of its host (the lower
 * driver's links: the simulated cable, the kernel extension). Per cable:
 *
 *   receive   Whoever polls (the backend through rx_next of any virtual link
 *             of the process, the optional relay thread, rdmany_relay) takes the
 *             cable's lock and reads the frames at the head of its stream. A
 *             burst for this node is copied into the queue of the virtual
 *             link it belongs to (cable, source node); a burst for another
 *             node is copied into the transit queue toward the cable it
 *             leaves by; anything else is dropped and counted. A frame is
 *             always copied out under the lock: on a shared cable a frame
 *             left in the lower link's ring can be overwritten by the other
 *             links' traffic before its owner looks at it.
 *   forward   Store and forward, a burst at a time: a burst leaves once all
 *             of its frames are here (at most 32 frames). A node with two
 *             cables forwards out of the one the burst did not arrive on;
 *             with one cable it drops; with more it takes, among the other
 *             cables, the one on which the destination was last heard with
 *             the fewest hops. A hop budget in the header ends loops, and a
 *             node drops its own bursts when they come back.
 *   transmit  Bursts never interleave on a cable: a unit (a local burst from
 *             a virtual link's staging buffer, or a burst in transit) is
 *             handed to the lower link whole, in as many pieces as that link
 *             takes, and nothing else starts before it has left.
 *
 * Raw frames (the backend's zero-copy operation, frames with no header) would
 * break that: a relay could not tell whose they are. On a virtual link they
 * are wrapped: the announcing burst says in its header how many bytes follow
 * (TBW_F_RAW), and this driver sends each piece the backend hands it as one
 * burst of kind TBK_RAWSEG, which the far end's driver unwraps into the same
 * frames. So every unit on a routed cable is a burst with a header. In-place
 * sending and receiving are not offered on virtual links (no RDMANY_LINK_CAP_RAW, no
 * RDMANY_LINK_CAP_PLACE): the backend copies.
 *
 * Flow control and loss. No hardware shortcut on a virtual link (no
 * RDMANY_LINK_CAP_HWFC): the backend's window, end to end, bounds what is in flight,
 * and a virtual link advertises a share of the cable's own receive window
 * (RDMANY_ROUTE_WINDOW), since the cable's ring is shared by every flow that
 * arrives on it. A relay never waits: what cannot leave at once stays in a
 * bounded transit queue, and a burst that finds it full is dropped whole. A
 * dropped burst is a gap in the far backend's sequence, which gives the link
 * up: nothing is delivered out of order or silently missing. RDMANY_LINK_CAP_KEEPALIVE
 * makes the backend notice a path that went away without a frame to show it.
 *
 * Beacons. Each node sends one small burst per period on each of its cables,
 * to every node; a node with two cables passes them on like any burst. So a
 * node learns, with no link open, which nodes are on which cable and how many
 * cables away (rdmany_route_seen; rdmany_info ring), which is what a device matrix is
 * written from, and what a node with more than two cables forwards by.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rdmany/link.h"
#include "rdmany/link_route.h"
#include "rdmany/wire.h"

#define RDMANY_ROUTE_BUDGET      64u             /* frames read from one cable per pass */
#define RDMANY_ROUTE_RAW_FRAMES  (RDMANY_LINK_BURST_MAX / RDMANY_LINK_FRAME - 1)   /* raw frames wrapped in one burst */

enum { RX_DROP = 0, RX_LOCAL = 1, RX_TRANSIT = 2 };

/* Frames in transit from one cable to another. One producer (whoever holds
 * the arrival cable's lock), one consumer (whoever holds the departure
 * cable's). Only whole bursts become visible to the consumer. */
struct rdmany_route_q {
	uint8_t *data;
	uint32_t *len;
	uint32_t cap;
	_Atomic uint32_t head, tail;
	uint32_t work;                  /* producer: frames of the burst still arriving */
};

struct rdmany_route_cable;

struct rdmany_route_vl {
	struct rdmany_link_end l;
	struct rdmany_route_cable *c;
	unsigned peer;
	uint8_t *stage;                 /* the burst the backend builds */
	int staged;                     /* handed out by tx_get */
	_Atomic int held;               /* its content is still leaving: no new burst yet */
	uint64_t raw_tx_left;           /* bytes of raw data owed after an announcing burst */
	/* received frames, in order: filled under the cable's lock, emptied by the backend */
	uint8_t *st_data;
	uint32_t *st_len;
	uint32_t st_cap;
	_Atomic uint32_t st_head, st_tail;
	uint32_t asm_len;               /* bytes of the raw frame under assembly */
	_Atomic int broken;
};

struct rdmany_route_cable {
	struct rdmany_link_end *low;
	int idx;
	atomic_flag lock;
	_Atomic uintptr_t owner;
	_Atomic int kick;               /* a burst in transit waits for this cable */
	_Atomic int dead;

	/* receive: the burst whose frames are arriving */
	uint32_t rx_left, rx_last;
	int rx_to, rx_first, rx_rawseg;
	uint32_t rx_raw_left;
	struct rdmany_route_vl *rx_vl;
	struct rdmany_route_q *rx_q;
	int rx_out;

	/* transmit: the unit that is leaving */
	const uint8_t *tx_data;         /* a local burst, contiguous; or */
	struct rdmany_route_q *tx_q;             /* a burst in transit, at the head of this queue */
	size_t tx_len, tx_done;
	uint32_t tx_frames;
	struct rdmany_route_vl *tx_vl;
	uint8_t *tx_own;                /* the rest of a burst whose virtual link closed while it was leaving */
	int tx_rr;

	struct rdmany_route_q q_in[RDMANY_ROUTE_MAX_CABLES];      /* q_in[a]: arrived on cable a, leaves by this one */
	struct rdmany_route_vl *vl[256];
	/* Written under this cable's lock (cable_rx_frame), read without it by the other cables' pumps
	 * (route_out), by rdmany_route_peer_gone and by the statistics (under g.mu only): relaxed atomic accesses
	 * (dist_of, heard_of), a value one frame old being as good as the last one */
	uint8_t dist[256];              /* cables to a node as last heard here, 0: never */
	uint64_t heard_ns[256];         /* when its beacon last came by this cable */
	uint64_t heard_session[256];
	uint64_t beacon_due;
	uint32_t beacon_tick;
	struct rdmany_route_cable_stats st;
};

static struct rdmany_route_node {
	pthread_mutex_t mu;
	int refs;
	const struct rdmany_link_ops *lower;
	unsigned me;
	unsigned nodes[RDMANY_ROUTE_MAX_NODES];
	int nnodes;
	int ncables;
	struct rdmany_route_cable cable[RDMANY_ROUTE_MAX_CABLES];
	uint32_t window, pool;
	uint64_t session, beacon_ns;
	int verbose;
	pthread_t relay;
	int relay_on;
	_Atomic int relay_stop;
	long relay_us;
} g = { .mu = PTHREAD_MUTEX_INITIALIZER };

#define TBRDBG(...) do { if (g.verbose) { fprintf(stderr, "rdmany: route node %u: ", g.me); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- configuration ----------------------------------------------------------------- */

/* This node's number and the other members of the fabric. 0; -1 when RDMANY_NODE is unset or out of range; -2 when
 * RDMANY_NODES holds an entry that is not a node number (said in a line): a member is never dropped without a word.
 * This node's own number and repeated ones are left out, so at most RDMANY_ROUTE_MAX_NODES remain. */
static int rdmany_route_config(unsigned *me, unsigned *nodes, int *nnodes)
{
	const char *v = getenv("RDMANY_NODE");
	unsigned long m = v && *v ? strtoul(v, NULL, 0) : 0;
	int n = 0;

	if (m < 1 || m > 254)
		return -1;
	*me = (unsigned)m;
	v = getenv("RDMANY_NODES");
	while (v && *v) {
		char *end;
		unsigned long k = strtoul(v, &end, 0);
		if (end == v || k < 1 || k > 254 || (*end && *end != ',')) {
			fprintf(stderr, "rdmany: RDMANY_NODES: '%.*s' is not a node number (1 to 254): no routed link is "
				"opened\n", (int)strcspn(v, ","), v);
			return -2;
		}
		int known = k == m;
		for (int i = 0; i < n; i++)
			known |= nodes[i] == k;
		if (!known) {
			if (n == RDMANY_ROUTE_MAX_NODES) {               /* cannot happen: there are no more numbers */
				fprintf(stderr, "rdmany: RDMANY_NODES: more than %d other nodes\n", RDMANY_ROUTE_MAX_NODES);
				return -2;
			}
			nodes[n++] = (unsigned)k;
		}
		v = *end == ',' ? end + 1 : end;
	}
	*nnodes = n;
	return 0;
}

static int spec_parse(const char *spec, int *cable, unsigned *node)
{
	char *end;
	if (!spec || spec[0] != 'c')
		return -1;
	long c = strtol(spec + 1, &end, 10);
	if (end == spec + 1 || *end != 'n' || c < 0 || c >= RDMANY_ROUTE_MAX_CABLES)
		return -1;
	const char *p = end + 1;
	unsigned long k = strtoul(p, &end, 10);
	if (end == p || *end || k < 1 || k > 254)
		return -1;
	*cable = (int)c;
	*node = (unsigned)k;
	return 0;
}

const struct rdmany_link_ops *rdmany_route_lower_default(void)
{
	const char *name = getenv("RDMANY_BACKEND");
	if (name && !strcmp(name, "sim-route"))
		return &rdmany_link_sim;
#ifdef __linux__
	if (name && !strcmp(name, "tb-route"))
		return &rdmany_link_tb_linux;
#endif
#ifdef __APPLE__
	if (name && !strcmp(name, "tb-route"))
		return &rdmany_link_tb_macos;
#endif
	return NULL;
}

static int rdmany_route_enumerate(const struct rdmany_link_ops *lower, char specs[][RDMANY_SPEC_MAX], int max)
{
	char low[RDMANY_ROUTE_MAX_CABLES][RDMANY_SPEC_MAX];
	unsigned me, nodes[RDMANY_ROUTE_MAX_NODES];
	int nn = 0, n = 0;

	int rc = rdmany_route_config(&me, nodes, &nn);
	if (rc) {
		if (rc == -1)
			fprintf(stderr, "rdmany: routed links need RDMANY_NODE=<1..254> (this node) and RDMANY_NODES=<the fabric's nodes>\n");
		return 0;
	}
	int nc = lower->enumerate(low, RDMANY_ROUTE_MAX_CABLES);
	if (nc > 0 && (long)nc * nn > max)
		fprintf(stderr, "rdmany: route node %u: %d cables and %d other nodes make %d virtual links, and the caller "
			"lists %d: the links from c%dn%u on are not listed\n", me, nc, nn, nc * nn, max, max / nn, nodes[max % nn]);
	for (int c = 0; c < nc; c++)
		for (int k = 0; k < nn && n < max; k++)
			snprintf(specs[n++], RDMANY_SPEC_MAX, "c%dn%u", c, nodes[k]);
	return n;
}

/* ---- locks --------------------------------------------------------------------------- */

/* 0, or -1 when this very thread holds the lock already (a signal handler that
 * calls the library interrupted it): the caller gives its operation up. */
/* A cable's statistics (c->st) are written by whoever holds the cable's lock and read by rdmany_route_get_stats under g.mu
 * alone: relaxed atomic accesses. One writer at a time, so an addition is a load and a store, with no locked
 * instruction on the frame path. */
#define ST_ADD(c, f, n) __atomic_store_n(&(c)->st.f, __atomic_load_n(&(c)->st.f, __ATOMIC_RELAXED) + (n), __ATOMIC_RELAXED)

static int cable_lock(struct rdmany_route_cable *c)
{
	uintptr_t me = (uintptr_t)pthread_self();
	while (atomic_flag_test_and_set_explicit(&c->lock, memory_order_acquire)) {
		if (atomic_load_explicit(&c->owner, memory_order_relaxed) == me)
			return -1;
		rdmany_arch_pause();
	}
	atomic_store_explicit(&c->owner, me, memory_order_relaxed);
	return 0;
}

static int cable_trylock(struct rdmany_route_cable *c)
{
	if (atomic_flag_test_and_set_explicit(&c->lock, memory_order_acquire))
		return -1;
	atomic_store_explicit(&c->owner, (uintptr_t)pthread_self(), memory_order_relaxed);
	return 0;
}

static void cable_tx_drive(struct rdmany_route_cable *c);

/* Release, unless a burst in transit asked for this cable meanwhile: whoever
 * holds the lock when that happens sends it, so that it never waits for the
 * next poll. */
static void cable_unlock(struct rdmany_route_cable *c)
{
	for (;;) {
		atomic_store_explicit(&c->owner, 0, memory_order_relaxed);
		atomic_flag_clear_explicit(&c->lock, memory_order_release);
		if (!atomic_load_explicit(&c->kick, memory_order_acquire))
			return;
		if (cable_trylock(c))
			return;                 /* its holder sees the request */
		atomic_store_explicit(&c->kick, 0, memory_order_release);
		cable_tx_drive(c);
	}
}

static void cable_kick(struct rdmany_route_cable *c)
{
	atomic_store_explicit(&c->kick, 1, memory_order_release);
	if (cable_trylock(c))
		return;
	atomic_store_explicit(&c->kick, 0, memory_order_release);
	cable_tx_drive(c);
	cable_unlock(c);
}

/* ---- queues -------------------------------------------------------------------------- */

static inline uint8_t *q_slot(struct rdmany_route_q *q, uint32_t i)
{
	return q->data + (size_t)(i % q->cap) * RDMANY_LINK_FRAME;
}

/* One more frame of the burst that is arriving. 0, or -1: no room. */
static int q_put(struct rdmany_route_q *q, const uint8_t *d, uint32_t len)
{
	uint32_t head = atomic_load_explicit(&q->head, memory_order_acquire);
	uint32_t i = atomic_load_explicit(&q->tail, memory_order_relaxed) + q->work;

	if (i - head >= q->cap)
		return -1;
	memcpy(q_slot(q, i), d, len);
	q->len[i % q->cap] = len;
	q->work++;
	return 0;
}

static inline uint8_t *st_slot(struct rdmany_route_vl *v, uint32_t i)
{
	return v->st_data + (size_t)(i % v->st_cap) * RDMANY_LINK_FRAME;
}

/* Room for one more frame; the frame handed out last stays whole. */
static inline int st_room(struct rdmany_route_vl *v, uint32_t tail)
{
	return tail - atomic_load_explicit(&v->st_head, memory_order_acquire) < v->st_cap - 1;
}

/* A virtual link whose queue overflowed received more than its window allows:
 * it is given up rather than fed a stream with a hole. */
static void st_overflow(struct rdmany_route_cable *c, struct rdmany_route_vl *v)
{
	if (!atomic_exchange(&v->broken, 1))
		fprintf(stderr, "rdmany: route node %u: link %s: more frames arrived than its window holds; the link is given up\n",
			g.me, v->l.spec);
	ST_ADD(c, drop_stash, 1);
}

static void st_push(struct rdmany_route_cable *c, struct rdmany_route_vl *v, const uint8_t *d, uint32_t len)
{
	uint32_t tail = atomic_load_explicit(&v->st_tail, memory_order_relaxed);

	if (atomic_load_explicit(&v->broken, memory_order_relaxed))
		return;
	if (!st_room(v, tail)) {
		st_overflow(c, v);
		return;
	}
	memcpy(st_slot(v, tail), d, len);
	v->st_len[tail % v->st_cap] = len;
	atomic_store_explicit(&v->st_tail, tail + 1, memory_order_release);
}

/* Raw data of a wrapped burst: back into frames of RDMANY_LINK_FRAME bytes, the last one of a piece shorter. */
static void st_raw(struct rdmany_route_cable *c, struct rdmany_route_vl *v, const uint8_t *d, uint32_t n)
{
	while (n && !atomic_load_explicit(&v->broken, memory_order_relaxed)) {
		uint32_t tail = atomic_load_explicit(&v->st_tail, memory_order_relaxed);
		if (!st_room(v, tail)) {
			st_overflow(c, v);
			return;
		}
		uint32_t k = RDMANY_LINK_FRAME - v->asm_len;
		if (k > n)
			k = n;
		memcpy(st_slot(v, tail) + v->asm_len, d, k);
		v->asm_len += k;
		d += k;
		n -= k;
		if (v->asm_len == RDMANY_LINK_FRAME) {
			v->st_len[tail % v->st_cap] = RDMANY_LINK_FRAME;
			v->asm_len = 0;
			atomic_store_explicit(&v->st_tail, tail + 1, memory_order_release);
		}
	}
}

static void st_raw_end(struct rdmany_route_vl *v)
{
	if (v->asm_len && !atomic_load_explicit(&v->broken, memory_order_relaxed)) {
		uint32_t tail = atomic_load_explicit(&v->st_tail, memory_order_relaxed);
		v->st_len[tail % v->st_cap] = v->asm_len;
		atomic_store_explicit(&v->st_tail, tail + 1, memory_order_release);
	}
	v->asm_len = 0;
}

/* ---- transmit ------------------------------------------------------------------------ */

/* Hand the unit that is leaving to the lower link, as far as it takes it now.
 * 1: nothing is leaving any more; 0: the link takes no more now. Lock held. */
static int cable_tx_push(struct rdmany_route_cable *c)
{
	struct rdmany_link_end *low = c->low;

	while (c->tx_len && c->tx_done < c->tx_len) {
		size_t cap = 0, left = c->tx_len - c->tx_done, take = left;
		uint8_t *b = low->ops->tx_get(low, &cap);
		if (!b)
			return 0;
		if (take > cap)
			take = cap & ~(size_t)(RDMANY_LINK_FRAME - 1);  /* whole frames, until the last piece */
		if (!take) {
			low->ops->tx_put(low, b, 0);
			return 0;
		}
		if (c->tx_q) {
			uint32_t head = atomic_load_explicit(&c->tx_q->head, memory_order_relaxed);
			for (size_t at = 0; at < take; at += RDMANY_LINK_FRAME) {
				size_t n = take - at < RDMANY_LINK_FRAME ? take - at : RDMANY_LINK_FRAME;
				memcpy(b + at, q_slot(c->tx_q, head + (uint32_t)((c->tx_done + at) / RDMANY_LINK_FRAME)), n);
			}
		} else {
			memcpy(b, c->tx_data + c->tx_done, take);
		}
		int rc = low->ops->tx_put(low, b, take);
		if (rc == -EAGAIN) {
			low->ops->tx_put(low, b, 0);
			return 0;
		}
		if (rc) {
			atomic_store(&c->dead, 1);
			return 0;
		}
		c->tx_done += take;
	}
	if (c->tx_len) {
		ST_ADD(c, tx_units, 1);
		if (c->tx_q)
			atomic_store_explicit(&c->tx_q->head, atomic_load_explicit(&c->tx_q->head, memory_order_relaxed) + c->tx_frames,
					      memory_order_release);
		if (c->tx_vl)
			atomic_store_explicit(&c->tx_vl->held, 0, memory_order_release);
		c->tx_len = c->tx_done = 0;
		c->tx_q = NULL;
		c->tx_data = NULL;
		c->tx_vl = NULL;
	}
	return 1;
}

/* Send what is leaving, then the bursts in transit that wait for this cable,
 * the arrival cables in turn. Lock held. */
static void cable_tx_drive(struct rdmany_route_cable *c)
{
	if (!c->low || atomic_load_explicit(&c->dead, memory_order_relaxed))
		return;
	for (;;) {
		if (!cable_tx_push(c))
			return;
		struct rdmany_route_q *q = NULL;
		for (int k = 0; k < g.ncables && !q; k++) {
			int a = (c->tx_rr + k) % g.ncables;
			struct rdmany_route_q *t = &c->q_in[a];
			if (t->data && atomic_load_explicit(&t->head, memory_order_relaxed) !=
				       atomic_load_explicit(&t->tail, memory_order_acquire)) {
				q = t;
				c->tx_rr = (a + 1) % g.ncables;
			}
		}
		if (!q)
			return;
		struct rdmany_wire_bhdr h;
		memcpy(&h, q_slot(q, atomic_load_explicit(&q->head, memory_order_relaxed)), sizeof(h));
		c->tx_q = q;
		c->tx_len = h.len;
		c->tx_done = 0;
		c->tx_frames = (h.len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
	}
}

/* ---- receive ------------------------------------------------------------------------- */

/* The cable a burst for `dst` that arrived on `c` leaves by, or -1. */
static inline unsigned dist_of(const struct rdmany_route_cable *c, unsigned node)
{
	return __atomic_load_n(&c->dist[node], __ATOMIC_RELAXED);
}

static inline uint64_t heard_of(const uint64_t *v)
{
	return __atomic_load_n(v, __ATOMIC_RELAXED);
}

static int route_out(struct rdmany_route_cable *c, unsigned dst)
{
	int best = -1;

	if (g.ncables == 2) {
		best = 1 - c->idx;
		return g.cable[best].low && !atomic_load_explicit(&g.cable[best].dead, memory_order_relaxed) ? best : -1;
	}
	for (int o = 0; o < g.ncables; o++) {
		struct rdmany_route_cable *x = &g.cable[o];
		if (o == c->idx || !x->low || atomic_load_explicit(&x->dead, memory_order_relaxed) || !dist_of(x, dst))
			continue;
		if (best < 0 || dist_of(x, dst) < dist_of(&g.cable[best], dst))
			best = o;
	}
	return best;
}

/* One frame from the cable's stream. Lock held. `kicks`: cables that got a burst to send. */
static void cable_rx_frame(struct rdmany_route_cable *c, const uint8_t *d, uint32_t len, unsigned *kicks)
{
	ST_ADD(c, rx_frames, 1);
	if (c->rx_left && len != (c->rx_left > 1 ? RDMANY_LINK_FRAME : c->rx_last)) {
		/* not the next frame of the burst: its sender stopped in the middle (a process that
		 * died), and this is the start of something else. What arrived of the burst is
		 * given up; a virtual link that got part of it sees a broken stream by itself. */
		ST_ADD(c, resync, 1);
		if (c->rx_to == RX_TRANSIT)
			c->rx_q->work = 0;
		else if (c->rx_to == RX_LOCAL && c->rx_rawseg)
			st_raw_end(c->rx_vl);
		c->rx_left = 0;
	}
	if (!c->rx_left) {
		struct rdmany_wire_bhdr h;
		uint32_t frames;

		if (len < sizeof(h)) {
			ST_ADD(c, drop_junk, 1);
			return;
		}
		memcpy(&h, d, sizeof(h));
		frames = (h.len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
		if (h.magic != RDMANY_WIRE_MAGIC || h.len < sizeof(h) || h.len > RDMANY_LINK_BURST_MAX || (h.len & 15) || h.kind < TBK_HELLO ||
		    h.kind > TBK_NODE || len != (frames > 1 ? RDMANY_LINK_FRAME : h.len) ||
		    (h.kind == TBK_RAWSEG && h.raw_len > h.len - sizeof(h)) || (h.kind == TBK_NODE && h.len != RDMANY_WIRE_BEACON_LEN)) {
			ST_ADD(c, drop_junk, 1);
			return;
		}
		c->rx_left = frames;
		c->rx_last = h.len - (frames - 1) * RDMANY_LINK_FRAME;
		c->rx_to = RX_DROP;
		c->rx_first = 1;
		c->rx_rawseg = 0;
		if (!(h.flags & TBW_F_ROUTED) || !h.src || !h.dst) {
			ST_ADD(c, drop_unrouted, 1);
		} else if (h.src == g.me) {
			if (h.kind != TBK_NODE)         /* a beacon that went round a ring ends here, as meant */
				ST_ADD(c, drop_loop, 1);
		} else {
			__atomic_store_n(&c->dist[h.src], (uint8_t)(h.hops + 1), __ATOMIC_RELAXED);
			if (h.kind == TBK_NODE) {
				struct rdmany_wire_beacon b;
				memcpy(&b, d + sizeof(h), sizeof(b));
				__atomic_store_n(&c->heard_ns[h.src], now_ns(), __ATOMIC_RELAXED);
				__atomic_store_n(&c->heard_session[h.src], b.session, __ATOMIC_RELAXED);
			}
			if (h.kind == TBK_NODE && h.dst != TBW_DST_ALL) {
				ST_ADD(c, drop_junk, 1);
			} else if (h.kind == TBK_NODE && (g.ncables != 2 || h.ttl <= 1 || route_out(c, h.dst) < 0)) {
				;                       /* heard; it goes no further from here */
			} else if (h.dst == g.me) {
				struct rdmany_route_vl *v = c->vl[h.src];
				if (v) {
					c->rx_to = RX_LOCAL;
					c->rx_vl = v;
					c->rx_rawseg = h.kind == TBK_RAWSEG;
					c->rx_raw_left = h.raw_len;
					v->asm_len = 0;
				} else {
					ST_ADD(c, drop_noport, 1);
				}
			} else {
				int out = route_out(c, h.dst);
				if (out < 0) {
					ST_ADD(c, drop_noroute, 1);
				} else if (h.ttl <= 1) {
					ST_ADD(c, drop_ttl, 1);
				} else {
					c->rx_to = RX_TRANSIT;
					c->rx_out = out;
					c->rx_q = &g.cable[out].q_in[c->idx];
					c->rx_q->work = 0;
				}
			}
		}
	}
	switch (c->rx_to) {
	case RX_LOCAL:
		ST_ADD(c, local_frames, 1);
		if (c->rx_rawseg) {
			uint32_t skip = c->rx_first ? (uint32_t)sizeof(struct rdmany_wire_bhdr) : 0, n = len - skip;
			if (n > c->rx_raw_left)
				n = c->rx_raw_left;     /* the rest is padding */
			st_raw(c, c->rx_vl, d + skip, n);
			c->rx_raw_left -= n;
		} else {
			st_push(c, c->rx_vl, d, len);
		}
		break;
	case RX_TRANSIT:
		if (q_put(c->rx_q, d, len)) {
			ST_ADD(c, drop_pool, 1);      /* the whole burst: its destination sees the gap */
			c->rx_q->work = 0;
			c->rx_to = RX_DROP;
		} else if (c->rx_first) {
			/* one hop taken */
			struct rdmany_wire_bhdr *h = (struct rdmany_wire_bhdr *)(void *)q_slot(c->rx_q, atomic_load_explicit(&c->rx_q->tail, memory_order_relaxed));
			h->ttl--;
			h->hops++;
		}
		break;
	default:
		break;
	}
	c->rx_first = 0;
	if (--c->rx_left == 0) {
		if (c->rx_to == RX_TRANSIT) {
			struct rdmany_route_q *q = c->rx_q;
			ST_ADD(c, transit_units, 1);
			ST_ADD(c, transit_frames, q->work);
			atomic_store_explicit(&q->tail, atomic_load_explicit(&q->tail, memory_order_relaxed) + q->work, memory_order_release);
			q->work = 0;
			*kicks |= 1u << c->rx_out;
		} else if (c->rx_to == RX_LOCAL && c->rx_rawseg) {
			st_raw_end(c->rx_vl);
		}
	}
}

/* Send what waits, read what arrived. Lock held. Returns the frames read. */
static int cable_pump(struct rdmany_route_cable *c, unsigned budget, unsigned *kicks)
{
	struct rdmany_link_end *low = c->low;
	int n = 0;

	if (!low || atomic_load_explicit(&c->dead, memory_order_relaxed))
		return 0;
	atomic_store_explicit(&c->kick, 0, memory_order_release);
	cable_tx_drive(c);
	if (g.beacon_ns && !c->tx_len && !(c->beacon_tick++ & 63)) {
		uint64_t now = now_ns();
		if (now >= c->beacon_due) {
			uint8_t buf[RDMANY_WIRE_BEACON_LEN];
			struct rdmany_wire_bhdr h = { .magic = RDMANY_WIRE_MAGIC, .kind = TBK_NODE, .flags = TBW_F_ROUTED, .len = RDMANY_WIRE_BEACON_LEN,
					     .dst = TBW_DST_ALL, .src = (uint8_t)g.me, .ttl = TBW_TTL_DEFAULT };
			struct rdmany_wire_beacon b = { .session = g.session, .cables = (uint32_t)g.ncables };
			memcpy(buf, &h, sizeof(h));
			memcpy(buf + sizeof(h), &b, sizeof(b));
			if (low->ops->tx_ctl(low, buf, sizeof(buf)) != -EAGAIN)
				c->beacon_due = now + g.beacon_ns;
		}
	}
	while (budget--) {
		const uint8_t *d;
		uint32_t len;
		int rc = low->ops->rx_next(low, &d, &len);
		if (rc == 0)
			break;
		if (rc < 0) {
			if (!atomic_exchange(&c->dead, 1))
				fprintf(stderr, "rdmany: route node %u: cable %d (%s) is given up: its link reported an error or lost frames\n",
					g.me, c->idx, low->spec);
			break;
		}
		cable_rx_frame(c, d, len, kicks);
		n++;
	}
	return n;
}

/* Every cable once: `own` first and for sure, the others if nobody is at them. */
static int node_pump(struct rdmany_route_cable *own)
{
	unsigned kicks = 0;
	int moved = 0;

	if (own && cable_lock(own) == 0) {
		moved += cable_pump(own, RDMANY_ROUTE_BUDGET, &kicks);
		cable_unlock(own);
	}
	for (int i = 0; i < g.ncables; i++) {
		struct rdmany_route_cable *c = &g.cable[i];
		if (c == own || !c->low || cable_trylock(c))
			continue;
		moved += cable_pump(c, RDMANY_ROUTE_BUDGET, &kicks);
		cable_unlock(c);
	}
	for (int i = 0; kicks && i < g.ncables; i++)
		if (kicks & (1u << i))
			cable_kick(&g.cable[i]);
	return moved;
}

int rdmany_route_pump(void)
{
	return g.refs ? node_pump(NULL) : 0;
}

static void *relay_main(void *arg)
{
	struct timespec nap = { g.relay_us / 1000000, (g.relay_us % 1000000) * 1000L };
	(void)arg;
	while (!atomic_load_explicit(&g.relay_stop, memory_order_relaxed)) {
		int moved = node_pump(NULL);
		if (g.relay_us)
			nanosleep(&nap, NULL);
		else if (!moved)
			rdmany_arch_pause();
	}
	return NULL;
}

/* ---- the node ------------------------------------------------------------------------ */

static void node_close_locked(void)
{
	if (g.relay_on) {
		atomic_store(&g.relay_stop, 1);
		pthread_join(g.relay, NULL);
		g.relay_on = 0;
	}
	for (int i = 0; i < g.ncables; i++) {
		struct rdmany_route_cable *c = &g.cable[i];
		if (c->low) {
			/* what is leaving goes out whole if the link takes it now */
			if (cable_lock(c) == 0) {
				cable_tx_drive(c);
				cable_unlock(c);
			}
			TBRDBG("cable %d (%s): %llu frames read, %llu for this node, %llu bursts passed on (%llu frames), %llu bursts sent; "
			       "dropped: %llu junk, %llu unrouted, %llu no link, %llu no route, %llu hop budget, %llu own, %llu pool full, "
			       "%llu queue full; %llu resyncs", i, c->low->spec, (unsigned long long)c->st.rx_frames,
			       (unsigned long long)c->st.local_frames, (unsigned long long)c->st.transit_units,
			       (unsigned long long)c->st.transit_frames, (unsigned long long)c->st.tx_units,
			       (unsigned long long)c->st.drop_junk, (unsigned long long)c->st.drop_unrouted,
			       (unsigned long long)c->st.drop_noport, (unsigned long long)c->st.drop_noroute,
			       (unsigned long long)c->st.drop_ttl, (unsigned long long)c->st.drop_loop, (unsigned long long)c->st.drop_pool,
			       (unsigned long long)c->st.drop_stash, (unsigned long long)c->st.resync);
			c->low->ops->close(c->low);
		}
		for (int a = 0; a < RDMANY_ROUTE_MAX_CABLES; a++) {
			free(c->q_in[a].data);
			free(c->q_in[a].len);
		}
		free(c->tx_own);
	}
	memset(g.cable, 0, sizeof(g.cable));
	g.ncables = 0;
	g.lower = NULL;
}

int rdmany_route_acquire(const struct rdmany_link_ops *lower)
{
	char low[RDMANY_ROUTE_MAX_CABLES][RDMANY_SPEC_MAX];
	const char *v;
	int rc = 0;

	if (!lower)
		return -EINVAL;
	pthread_mutex_lock(&g.mu);
	if (g.refs) {
		if (g.lower != lower)
			rc = -EBUSY;
		else
			g.refs++;
		pthread_mutex_unlock(&g.mu);
		return rc;
	}
	if (rdmany_route_config(&g.me, g.nodes, &g.nnodes)) {
		pthread_mutex_unlock(&g.mu);
		return -EINVAL;
	}
	g.verbose = (v = getenv("RDMANY_DEBUG")) && atoi(v);
	g.lower = lower;
	g.ncables = lower->enumerate(low, RDMANY_ROUTE_MAX_CABLES);
	if (g.ncables < 0)
		g.ncables = 0;
	g.pool = (v = getenv("RDMANY_ROUTE_POOL")) && *v ? (uint32_t)strtoul(v, NULL, 0) : 1024;
	g.beacon_ns = ((v = getenv("RDMANY_ROUTE_BEACON_MS")) && *v ? strtoull(v, NULL, 0) : 100ull) * 1000000ull;
	g.session = now_ns() ^ ((uint64_t)getpid() << 40) ^ 0x9E3779B97F4A7C15ull;
	if (g.pool < 2 * (RDMANY_LINK_BURST_MAX / RDMANY_LINK_FRAME))
		g.pool = 2 * (RDMANY_LINK_BURST_MAX / RDMANY_LINK_FRAME);
	uint32_t low_window = 0;
	int open = 0;
	for (int i = 0; i < g.ncables; i++) {
		struct rdmany_route_cable *c = &g.cable[i];
		c->idx = i;
		atomic_flag_clear(&c->lock);
		if (lower->open(low[i], &c->low)) {
			c->low = NULL;
			fprintf(stderr, "rdmany: route node %u: cable %d (%s) does not open: left out\n", g.me, i, low[i]);
			continue;
		}
		open++;
		snprintf(c->st.lower, sizeof(c->st.lower), "%s", c->low->spec);
		if (!low_window || c->low->rx_window < low_window)
			low_window = c->low->rx_window;
		for (int a = 0; a < g.ncables; a++) {
			if (a == i)
				continue;
			c->q_in[a].cap = g.pool;
			c->q_in[a].data = malloc((size_t)g.pool * RDMANY_LINK_FRAME);
			c->q_in[a].len = calloc(g.pool, sizeof(uint32_t));
			if (!c->q_in[a].data || !c->q_in[a].len)
				rc = -ENOMEM;
		}
	}
	if (!open && !rc)
		rc = -ENODEV;
	/* A virtual link's window: a share of the cable's, which every flow arriving on the cable uses. */
	g.window = (v = getenv("RDMANY_ROUTE_WINDOW")) && *v ? (uint32_t)strtoul(v, NULL, 0) : low_window / 4;
	if (g.window > low_window)
		g.window = low_window;
	if (g.window < 32)
		g.window = 32;
	if (rc) {
		node_close_locked();
		pthread_mutex_unlock(&g.mu);
		return rc;
	}
	g.refs = 1;
	TBRDBG("%d cable(s) of the %s link driver, %d other node(s), virtual link window %u frames, transit pool %u frames", g.ncables,
	       lower->name, g.nnodes, g.window, g.pool);
	if ((v = getenv("RDMANY_ROUTE_RELAY")) && *v) {
		g.relay_us = atol(v);
		atomic_store(&g.relay_stop, 0);
		if (pthread_create(&g.relay, NULL, relay_main, NULL) == 0)
			g.relay_on = 1;
	}
	pthread_mutex_unlock(&g.mu);
	return 0;
}

void rdmany_route_release(void)
{
	pthread_mutex_lock(&g.mu);
	if (g.refs && --g.refs == 0)
		node_close_locked();
	pthread_mutex_unlock(&g.mu);
}

void rdmany_route_get_stats(struct rdmany_route_stats *out)
{
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&g.mu);
	out->node = g.me;
	out->ncables = g.refs ? g.ncables : 0;
	for (int i = 0; i < out->ncables; i++) {
		const struct rdmany_route_cable_stats *s = &g.cable[i].st;
		struct rdmany_route_cable_stats *o = &out->cable[i];
		/* the counters as their writers store them, without the cable's lock (ST_ADD); the name is g.mu's */
#define ST_GET(f) (o->f = __atomic_load_n(&s->f, __ATOMIC_RELAXED))
		memcpy(o->lower, s->lower, sizeof(o->lower));
		ST_GET(rx_frames);
		ST_GET(local_frames);
		ST_GET(transit_units);
		ST_GET(transit_frames);
		ST_GET(tx_units);
		ST_GET(drop_junk);
		ST_GET(drop_unrouted);
		ST_GET(drop_noport);
		ST_GET(drop_noroute);
		ST_GET(drop_ttl);
		ST_GET(drop_loop);
		ST_GET(drop_pool);
		ST_GET(drop_stash);
		ST_GET(resync);
#undef ST_GET
		o->dead = !g.cable[i].low || atomic_load(&g.cable[i].dead);
	}
	pthread_mutex_unlock(&g.mu);
}

int rdmany_route_seen(struct rdmany_route_seen *out, int max)
{
	int n = 0;
	uint64_t now = now_ns();

	pthread_mutex_lock(&g.mu);
	for (int i = 0; g.refs && i < g.ncables; i++) {
		struct rdmany_route_cable *c = &g.cable[i];
		for (unsigned hops = 1; hops < 255; hops++)
			for (unsigned node = 1; node < 255 && n < max; node++) {
				if (dist_of(c, node) != hops)
					continue;
				out[n].cable = i;
				out[n].node = node;
				out[n].hops = hops;
				uint64_t when = heard_of(&c->heard_ns[node]);
				out[n].session = heard_of(&c->heard_session[node]);
				out[n].age_ms = when ? (unsigned)((now - when) / 1000000ull) : 0;
				n++;
			}
	}
	pthread_mutex_unlock(&g.mu);
	return n;
}

int rdmany_route_describe(const char *spec, struct rdmany_route_dev *out)
{
	int cable;
	unsigned node;

	if (spec_parse(spec, &cable, &node))
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->cable = cable;
	out->node = node;
	pthread_mutex_lock(&g.mu);
	if (g.refs && cable < g.ncables && g.cable[cable].low) {
		snprintf(out->lower, sizeof(out->lower), "%s", g.cable[cable].low->spec);
		out->hops = dist_of(&g.cable[cable], node);
	}
	pthread_mutex_unlock(&g.mu);
	return 0;
}

/* ---- the link driver ----------------------------------------------------------------- */

static void rdmany_route_close(struct rdmany_link_end *l)
{
	struct rdmany_route_vl *v = (struct rdmany_route_vl *)l;
	struct rdmany_route_cable *c = v->c;

	if (cable_lock(c) == 0) {
		cable_tx_drive(c);
		if (c->tx_vl == v) {
			/* its last burst is still leaving: the cable keeps a copy and finishes it */
			if (!c->tx_own)
				c->tx_own = malloc(RDMANY_LINK_BURST_MAX);
			if (c->tx_own) {
				memcpy(c->tx_own, c->tx_data, c->tx_len);
				c->tx_data = c->tx_own;
			} else {
				atomic_store(&c->dead, 1);      /* a truncated burst would misframe the cable */
				c->tx_len = c->tx_done = 0;
				c->tx_data = NULL;
			}
			c->tx_vl = NULL;
		}
		if (c->rx_vl == v && c->rx_to == RX_LOCAL)
			c->rx_to = RX_DROP;
		c->vl[v->peer] = NULL;
		cable_unlock(c);
	}
	free(v->stage);
	free(v->st_data);
	free(v->st_len);
	free(v);
	rdmany_route_release();
}

static int rdmany_route_open(const struct rdmany_link_ops *lower, const struct rdmany_link_ops *self, const char *spec, struct rdmany_link_end **out)
{
	int cable, rc;
	unsigned node;

	if (spec_parse(spec, &cable, &node))
		return -EINVAL;
	if ((rc = rdmany_route_acquire(lower)))
		return rc;
	struct rdmany_route_cable *c = cable < g.ncables ? &g.cable[cable] : NULL;
	int member = 0;
	for (int i = 0; i < g.nnodes; i++)
		member |= g.nodes[i] == node;
	if (!c || !c->low || !member) {
		rdmany_route_release();
		return -ENODEV;
	}
	struct rdmany_route_vl *v = calloc(1, sizeof(*v));
	if (v) {
		v->st_cap = 2 * g.window + 2;
		v->stage = malloc(RDMANY_LINK_BURST_MAX);
		v->st_data = malloc((size_t)v->st_cap * RDMANY_LINK_FRAME);
		v->st_len = calloc(v->st_cap, sizeof(uint32_t));
	}
	if (!v || !v->stage || !v->st_data || !v->st_len) {
		if (v) {
			free(v->stage);
			free(v->st_data);
			free(v->st_len);
			free(v);
		}
		rdmany_route_release();
		return -ENOMEM;
	}
	v->c = c;
	v->peer = node;
	v->l.ops = self;
	snprintf(v->l.spec, sizeof(v->l.spec), "c%dn%u", cable, node);
	v->l.port = g.me;
	v->l.peer_port = node;
	/* names the pair in the GID; both ends compute the same */
	unsigned lo = g.me < node ? g.me : node, hi = g.me < node ? node : g.me;
	v->l.cable_id = (lo * 31u + hi) & 0xFFu;
	v->l.rx_window = g.window;
	v->l.speed = c->low->speed;
	/* Stage R2 where the cable can: a virtual link hands out its bursts in the order they came, so a unit sent
	 * again reaches the backend, and a burst a relay dropped (its transit queue full) becomes a loss the far end
	 * asks to be made good. A damaged frame on the cable still gives the cable up (cable_pump). */
	v->l.caps = RDMANY_LINK_CAP_KEEPALIVE | RDMANY_LINK_CAP_RAW_PIECES | (c->low->caps & RDMANY_LINK_CAP_R2);
	/* A cable whose host interface dozes without frames (link.h, keep_frame_us; the AMD policy of
	 * tb_link_linux.c): the backend keeps a frame leaving on this virtual link while its owner polls, as on a
	 * plain link, and the warm option's padding likewise. The register part of a keeper needs nothing here:
	 * it runs in the lower link's own receive poll, which this driver calls for every cable. */
	v->l.keep_frame_us = c->low->keep_frame_us;
	v->l.keep_warm_mbps = c->low->keep_warm_mbps;
	rc = -EBUSY;
	if (cable_lock(c) == 0) {
		if (!c->vl[node]) {
			c->vl[node] = v;
			rc = 0;
		}
		cable_unlock(c);
	}
	if (rc) {
		free(v->stage);
		free(v->st_data);
		free(v->st_len);
		free(v);
		rdmany_route_release();
		return rc;
	}
	*out = &v->l;
	return 0;
}

static uint8_t *rdmany_route_tx_get(struct rdmany_link_end *l, size_t *cap)
{
	struct rdmany_route_vl *v = (struct rdmany_route_vl *)l;

	if (v->staged)
		return NULL;
	if (atomic_load_explicit(&v->held, memory_order_acquire)) {
		/* the last burst is still leaving: help it out */
		if (cable_lock(v->c) == 0) {
			cable_tx_drive(v->c);
			cable_unlock(v->c);
		}
		if (atomic_load_explicit(&v->held, memory_order_acquire))
			return NULL;
	}
	v->staged = 1;
	if (v->raw_tx_left) {
		/* raw data: a header of this driver's goes in front of it */
		*cap = (size_t)RDMANY_ROUTE_RAW_FRAMES * RDMANY_LINK_FRAME;
		return v->stage + sizeof(struct rdmany_wire_bhdr);
	}
	*cap = RDMANY_LINK_BURST_MAX;
	return v->stage;
}

/* Start sending the unit in the staging buffer. Lock held. 0, -EAGAIN, -EIO. */
static int vl_send(struct rdmany_route_vl *v, size_t ulen)
{
	struct rdmany_route_cable *c = v->c;

	if (atomic_load_explicit(&c->dead, memory_order_relaxed))
		return -EIO;
	cable_tx_drive(c);                      /* what is leaving, and what waits in transit, goes first */
	if (c->tx_len)
		return -EAGAIN;
	c->tx_data = v->stage;
	c->tx_q = NULL;
	c->tx_len = ulen;
	c->tx_done = 0;
	c->tx_vl = v;
	atomic_store_explicit(&v->held, 1, memory_order_release);
	cable_tx_push(c);
	if (atomic_load_explicit(&c->dead, memory_order_relaxed)) {
		c->tx_len = c->tx_done = 0;
		c->tx_data = NULL;
		c->tx_vl = NULL;
		atomic_store_explicit(&v->held, 0, memory_order_release);
		return -EIO;
	}
	if (c->tx_len && !c->tx_done) {
		/* nothing of it left: the backend keeps its burst and asks again */
		c->tx_len = 0;
		c->tx_data = NULL;
		c->tx_vl = NULL;
		atomic_store_explicit(&v->held, 0, memory_order_release);
		return -EAGAIN;
	}
	return 0;                               /* gone, or leaving (held until then) */
}

static int rdmany_route_tx_put(struct rdmany_link_end *l, uint8_t *burst, size_t len)
{
	struct rdmany_route_vl *v = (struct rdmany_route_vl *)l;
	struct rdmany_route_cable *c = v->c;
	struct rdmany_wire_bhdr h;
	size_t ulen;
	uint64_t raw_next = v->raw_tx_left;
	int rc;

	if (!v->staged || len > RDMANY_LINK_BURST_MAX)
		return -EIO;
	if (!len) {
		v->staged = 0;                  /* given back unsent; raw data that was owed is not coming */
		v->raw_tx_left = 0;
		return 0;
	}
	if (v->raw_tx_left) {
		if (burst != v->stage + sizeof(h) || len > (size_t)RDMANY_ROUTE_RAW_FRAMES * RDMANY_LINK_FRAME)
			return -EIO;
		size_t padded = (len + 15) & ~(size_t)15;
		memset(burst + len, 0, padded - len);
		h = (struct rdmany_wire_bhdr){ .magic = RDMANY_WIRE_MAGIC, .kind = TBK_RAWSEG, .flags = TBW_F_ROUTED, .len = (uint32_t)(sizeof(h) + padded),
				      .dst = (uint8_t)v->peer, .src = (uint8_t)g.me, .ttl = TBW_TTL_DEFAULT, .raw_len = (uint32_t)len };
		memcpy(v->stage, &h, sizeof(h));
		ulen = sizeof(h) + padded;
		raw_next = v->raw_tx_left > len ? v->raw_tx_left - len : 0;
	} else {
		if (burst != v->stage || len < sizeof(h) || (len & 15))
			return -EIO;
		memcpy(&h, burst, sizeof(h));
		if (h.magic != RDMANY_WIRE_MAGIC || h.len != len)
			return -EIO;
		h.flags |= TBW_F_ROUTED;
		h.dst = (uint8_t)v->peer;
		h.src = (uint8_t)g.me;
		h.ttl = TBW_TTL_DEFAULT;
		h.hops = 0;
		memcpy(burst, &h, sizeof(h));
		ulen = len;
		raw_next = h.kind == TBK_OPS && (h.flags & TBW_F_RAW) ? h.raw_len : 0;
	}
	if (cable_lock(c))
		return -EAGAIN;
	rc = vl_send(v, ulen);
	cable_unlock(c);
	if (rc)
		return rc;
	v->staged = 0;
	v->raw_tx_left = raw_next;
	return 0;
}

static int rdmany_route_tx_ctl(struct rdmany_link_end *l, const void *data, size_t len)
{
	struct rdmany_route_vl *v = (struct rdmany_route_vl *)l;
	struct rdmany_route_cable *c = v->c;
	uint8_t buf[RDMANY_LINK_FRAME];
	struct rdmany_wire_bhdr h;
	int rc;

	if (len < sizeof(h) || len > RDMANY_LINK_FRAME)
		return -EIO;
	memcpy(buf, data, len);
	memcpy(&h, buf, sizeof(h));
	if (h.magic != RDMANY_WIRE_MAGIC || h.len != len)
		return -EIO;
	h.flags |= TBW_F_ROUTED;
	h.dst = (uint8_t)v->peer;
	h.src = (uint8_t)g.me;
	h.ttl = TBW_TTL_DEFAULT;
	h.hops = 0;
	memcpy(buf, &h, sizeof(h));
	v->raw_tx_left = 0;                     /* a frame with a header ends whatever raw data was owed */
	if (cable_lock(c))
		return -EAGAIN;
	if (atomic_load_explicit(&c->dead, memory_order_relaxed)) {
		rc = -EIO;
	} else {
		cable_tx_drive(c);
		rc = c->tx_len ? -EAGAIN : c->low->ops->tx_ctl(c->low, buf, len);
		if (rc == 0)
			ST_ADD(c, tx_units, 1);
	}
	cable_unlock(c);
	return rc;
}

static int rdmany_route_rx_next(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len)
{
	struct rdmany_route_vl *v = (struct rdmany_route_vl *)l;

	for (int pass = 0; pass < 2; pass++) {
		uint32_t head = atomic_load_explicit(&v->st_head, memory_order_relaxed);
		if (head != atomic_load_explicit(&v->st_tail, memory_order_acquire)) {
			*data = st_slot(v, head);
			*len = v->st_len[head % v->st_cap];
			atomic_store_explicit(&v->st_head, head + 1, memory_order_release);
			return 1;
		}
		if (pass || atomic_load_explicit(&v->broken, memory_order_relaxed))
			break;
		node_pump(v->c);
	}
	if (atomic_load_explicit(&v->broken, memory_order_relaxed) || atomic_load_explicit(&v->c->dead, memory_order_relaxed))
		return -EIO;
	return 0;
}

/* Only the node at the other end of the cable can be seen to be gone; a node
 * further away, or a relay, is the keep-alive's business. */
static int rdmany_route_peer_gone(struct rdmany_link_end *l)
{
	struct rdmany_route_vl *v = (struct rdmany_route_vl *)l;
	struct rdmany_link_end *low = v->c->low;

	if (dist_of(v->c, v->peer) != 1 || !low->ops->peer_gone)
		return 0;
	return low->ops->peer_gone(low);
}

#define RDMANY_ROUTE_DRIVER(NAME, LOWER) \
	static int NAME##_enumerate(char specs[][RDMANY_SPEC_MAX], int max) { return rdmany_route_enumerate(&(LOWER), specs, max); } \
	static int NAME##_open(const char *spec, struct rdmany_link_end **out) { return rdmany_route_open(&(LOWER), &NAME, spec, out); } \
	const struct rdmany_link_ops NAME = { \
		.name = "route", .enumerate = NAME##_enumerate, .open = NAME##_open, .close = rdmany_route_close, \
		.tx_get = rdmany_route_tx_get, .tx_put = rdmany_route_tx_put, .tx_ctl = rdmany_route_tx_ctl, .rx_next = rdmany_route_rx_next, \
		.peer_gone = rdmany_route_peer_gone, \
	};

RDMANY_ROUTE_DRIVER(rdmany_link_route_sim, rdmany_link_sim)
#ifdef __linux__
RDMANY_ROUTE_DRIVER(rdmany_link_route_tb_linux, rdmany_link_tb_linux)
#endif
#ifdef __APPLE__
RDMANY_ROUTE_DRIVER(rdmany_link_route_tb_macos, rdmany_link_tb_macos)
#endif
