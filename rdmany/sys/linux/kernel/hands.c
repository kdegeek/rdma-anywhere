// SPDX-License-Identifier: GPL-2.0-only
/*
 * hands.c - rdmany_tb: what a release of a context's lane hands to the lane of the context's regions, so that their
 * pages outlive the descriptors posted into them (linkcore.h, orphans). Called by ibdev.c under the context's lock.
 *
 * Also compiled in user space with the link core's model (tests/rdmany/linkcore), which runs these functions as the module
 * has them. They were in ibdev.c, which the model cannot compile.
 */
#ifdef __KERNEL__
#include <linux/bug.h>
#endif
#include "hands.h"

void rdmanyk_hands_free(struct list_head *hands)
{
	struct rdmanyk_pin_hand *h, *tmp;

	list_for_each_entry_safe(h, tmp, hands, spare) {
		list_del(&h->spare);
		kfree(h);
	}
}

/*
 * The context's lock held. One node for each region of the context, made before a lane of the context is let go,
 * so that the release cannot fail half-way; none when no descriptor of the lane can point into registered memory
 * (mem_seen clear: the kernel wrote every descriptor from the lane's own buffers). 0, or -ENOMEM with nothing made.
 */
int rdmanyk_hands_make(struct list_head *mrs, struct lcore_lane *ln, struct list_head *hands)
{
	struct rdmanyk_mr *mr;

	if (!READ_ONCE(ln->mem_seen))
		return 0;
	list_for_each_entry(mr, mrs, node) {
		struct rdmanyk_pin_hand *h = kzalloc(sizeof(*h), GFP_KERNEL);

		if (!h) {
			rdmanyk_hands_free(hands);
			return -ENOMEM;
		}
		list_add_tail(&h->spare, hands);
	}
	return 0;
}

/*
 * The context's lock held, the lane's mappings gone (so a process that writes descriptors itself can post nothing
 * more): every region of the context is handed to the lane, which keeps its pages until the descriptors posted now
 * have turned (lcore_orphan_add()). A descriptor of a lane can point only into a region of the lane's own context
 * (POST_MEM and MR_SEGS take the caller's regions alone, rdmanyk_mr_own()), and each such region is handed either
 * here, while it is registered, or at its deregistration, while the lane is still the context's
 * (rdmanyk_dereg_mr()): whichever comes first, the region's pages outlive what was posted into it. What the core
 * then assumes when it parks the lane (linkcore.c, lcore_park(): no orphan, so no region of the owner that left is
 * under a descriptor) is this function's to make true.
 */
void lcore_hand_regions(struct list_head *mrs, struct lcore_lane *ln, struct list_head *hands)
{
	struct rdmanyk_mr *mr;

	/*
	 * No node at all: rdmanyk_hands_make() found that no descriptor of the lane can point into registered memory
	 * (mem_seen clear) and made none, and there is nothing to hand. Without this the first region met an empty
	 * list and the warning below fired at a RELEASE by a context that holds a region (55a2d6a5 on); the warning
	 * is for fewer nodes than regions, which is a fault (the model's t_release_unposted()).
	 */
	if (list_empty(hands))
		return;
	list_for_each_entry(mr, mrs, node) {
		struct rdmanyk_pin_hand *h = list_first_entry_or_null(hands, struct rdmanyk_pin_hand, spare);

		if (WARN_ON_ONCE(!h))	/* one was made per region, under the same lock */
			break;
		list_del(&h->spare);
		h->pin = mr->pin;
		h->o.release = rdmanyk_pin_hand_release;
		atomic_inc(&mr->pin->refs);
		if (!lcore_orphan_add(ln, &h->o)) {
			/* nothing posted now can be under a descriptor: not this region, nor any after it */
			atomic_dec(&mr->pin->refs);
			kfree(h);
			break;
		}
	}
}
