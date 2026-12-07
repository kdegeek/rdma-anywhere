/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hands.h - rdmany_tb, internal: a region's pinned pages, and what a release of a lane hands to the lane of its
 * context's regions (hands.c).
 *
 * Out of ibdev.c so that the link core's model (tests/rdmany/linkcore) compiles the release's own code, not a copy of it:
 * nothing here needs the RDMA core beyond struct ib_mr's place in struct rdmanyk_mr (the model gives it a stand-in).
 */
#ifndef RDMANYK_HANDS_H
#define RDMANYK_HANDS_H

#include "linkcore.h"
#ifdef __KERNEL__
#include <linux/atomic.h>
#include <rdma/ib_verbs.h>
#endif

struct rdmanyk_pin;
struct rdmanyk_ucontext;

struct rdmanyk_pin_ref {
	struct lcore_orphan o;
	struct rdmanyk_pin *pin;
};

/*
 * A region handed to a lane that its context lets go (lcore_hand_regions()): a node of its own for each such
 * release, made before the release, so that the pin's per-slot nodes (ref[], used by rdmanyk_dereg_mr() for the
 * lanes still in the context) are never put on a second list when a new lane takes the slot before the
 * region is deregistered.
 */
struct rdmanyk_pin_hand {
	struct lcore_orphan o;
	struct rdmanyk_pin *pin;
	struct list_head spare;		/* in the release's list until used */
};

/*
 * The pinned pages of a region. They outlive the region's deregistration
 * while a running lane of the same context may still hold a descriptor that
 * points into them (linkcore.h, orphans), and with it the RDMA device they were
 * registered through (rdmanyk_pin_put()).
 */
struct rdmanyk_pin {
	struct ib_umem *umem;
	atomic_t refs;
	struct rdmanyk_pin_ref ref[RDMANY_TB_MAX_LANES];
	struct lcore_pos *high;		/* a mapped address is at or above 4 GiB: counted there */
	struct device *dev;		/* the RDMA device's own, with a reference: its memory */
};

struct rdmanyk_mr {
	struct ib_mr ibmr;
	struct rdmanyk_ucontext *uc;
	struct list_head node;		/* in uc->mrs, under uc->lock */
	struct rdmanyk_pin *pin;
	u64 length;
	int access;
};

/* hands.c; `mrs` is a context's list of regions (struct rdmanyk_mr, node), under the context's lock */
void rdmanyk_hands_free(struct list_head *hands);
int rdmanyk_hands_make(struct list_head *mrs, struct lcore_lane *ln, struct list_head *hands);
void lcore_hand_regions(struct list_head *mrs, struct lcore_lane *ln, struct list_head *hands);

/* the front end's (ibdev.c): a node of a region handed to a lane, let go (the pin's reference goes) */
void rdmanyk_pin_hand_release(struct lcore_orphan *o);

#endif
