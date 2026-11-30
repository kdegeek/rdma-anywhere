/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * link_route.h - the routing link driver (link_route.c): what a tool needs
 * beyond the frame-link interface of link.h.
 *
 * A set of hosts joined by cables (a ring, a triangle, a chain) is a fabric of
 * numbered nodes. One process is one node: it holds every cable of its host
 * and offers one virtual link per (cable, other node). A burst for a node that
 * is not at the other end of the cable is passed on by the node in between,
 * out of its other cable. the engine's design notes, section 15.
 *
 *   RDMANY_NODE=<1..254>     this node's number
 *   RDMANY_NODES=<list>      the fabric's members (this node may be in it)
 *   RDMANY_ROUTE_WINDOW=N      receive window of a virtual link in frames
 *                             (default: a quarter of the cable's own window)
 *   RDMANY_ROUTE_POOL=N        frames a node keeps in transit per pair of
 *                             cables (default 1024)
 *   RDMANY_ROUTE_BEACON_MS=N   period of the node's beacon on each cable (default
 *                             100; 0: none). Beacons tell every node who is on
 *                             which cable and how far, before any link is open
 *   RDMANY_ROUTE_RELAY=US      a thread of this process moves frames on every
 *                             cable each US microseconds (0: without pause).
 *                             Default: no thread; frames move when a thread
 *                             of the process polls any of its virtual links
 *
 * A virtual link is named "c<cable>n<node>": cable is the position of the
 * cable in the lower driver's own order, node the far node's number. Devices
 * are listed cable by cable, and within a cable in the order of RDMANY_NODES.
 */
#ifndef RDMANY_LINK_ROUTE_H
#define RDMANY_LINK_ROUTE_H

#include "rdmany/link.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RDMANY_ROUTE_MAX_CABLES  4
#define RDMANY_ROUTE_MAX_NODES   253     /* other members of a fabric: every node number (1 to 254) but this node's, so that
                                 * RDMANY_NODES cannot name more; a bad entry is refused, never skipped */

struct rdmany_route_cable_stats {
	char lower[RDMANY_SPEC_MAX];       /* the cable's name in the lower driver */
	int dead;
	uint64_t rx_frames;             /* frames read from the cable */
	uint64_t local_frames;          /* of them, for a virtual link of this node */
	uint64_t transit_units, transit_frames;  /* bursts and frames passed on, counted where they arrive */
	uint64_t tx_units;              /* bursts handed to the cable, local and passed on */
	uint64_t drop_junk;             /* frames that are no burst header where one is due */
	uint64_t drop_unrouted;         /* bursts with no routing fields (a peer that does not route) */
	uint64_t drop_noport;           /* for this node, from a node it has no open virtual link to on this cable */
	uint64_t drop_noroute;          /* for another node, and no other cable to pass them to */
	uint64_t drop_ttl;              /* hop budget used up */
	uint64_t drop_loop;             /* this node's own bursts come back */
	uint64_t drop_pool;             /* the transit pool was full */
	uint64_t drop_stash;            /* a virtual link's queue was full: that link is given up */
	uint64_t resync;                /* the frame stream lost its framing (a sender died in mid-burst) */
};

struct rdmany_route_stats {
	unsigned node;
	int ncables;
	struct rdmany_route_cable_stats cable[RDMANY_ROUTE_MAX_CABLES];
};

struct rdmany_route_dev {
	int cable;                      /* position of the cable */
	unsigned node;                  /* the far node */
	unsigned hops;                  /* cables to that node as last heard on this cable, 0: not heard */
	char lower[RDMANY_SPEC_MAX];       /* the cable's name in the lower driver, "" when the node is not open */
};

/* A node as heard on one cable (its beacons, or its bursts). */
struct rdmany_route_seen {
	int cable;
	unsigned node;
	unsigned hops;                  /* cables to it by this cable */
	uint64_t session;               /* 0: heard through its bursts only */
	unsigned age_ms;                /* since it was last heard there */
};

/* The lower driver the routing driver named by RDMANY_BACKEND sits on
 * ("sim-route": the simulated link; "tb-route": the kernel extension), or NULL. */
const struct rdmany_link_ops *rdmany_route_lower_default(void);

/* Open this process's node on the cables of `lower` (once; later calls take a
 * reference) and release it. A process that only passes frames on (a relay
 * that is no rank) holds the node this way and calls rdmany_route_pump. 0 or -errno. */
int rdmany_route_acquire(const struct rdmany_link_ops *lower);
void rdmany_route_release(void);

/* Move what is waiting on every cable: frames handled. Safe from any thread. */
int rdmany_route_pump(void);

void rdmany_route_get_stats(struct rdmany_route_stats *out);

/* The nodes heard so far, cable by cable, nearest first: their count (at most max). */
int rdmany_route_seen(struct rdmany_route_seen *out, int max);

/* What a virtual link's name stands for. 0, or -EINVAL. */
int rdmany_route_describe(const char *spec, struct rdmany_route_dev *out);

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_LINK_ROUTE_H */
